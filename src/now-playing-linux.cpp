/*
Spotify Now Playing for OBS (Linux)
Copyright (C) 2026 urmamge

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

/* Same source as now-playing.cpp (Windows), with the Linux pieces swapped in:
 * - song info from Spotify's MPRIS interface on the session D-Bus instead of WinRT media sessions
 * - album art downloaded from the MPRIS art URL with libcurl
 * - drawing with QPainter into a premultiplied ARGB32 QImage (= BGRA bytes) instead of GDI+ */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QUrl>
#include <QtCore/QVariantMap>
#include <QtDBus/QDBusArgument>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusConnectionInterface>
#include <QtDBus/QDBusInterface>
#include <QtDBus/QDBusReply>
#include <QtDBus/QDBusVariant>
#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QFontMetricsF>
#include <QtGui/QImage>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>

#include <curl/curl.h>

#include <obs-module.h>
#include <plugin-support.h>

/* Layout of Spotify's desktop player bar at 1x, measured from the app. */
namespace layout {
constexpr float height = 84.0f;
constexpr float art_x = 15.0f;
constexpr float art_y = 13.0f;
constexpr float art_size = 56.0f;
constexpr float text_x = 86.0f;
constexpr float title_y = 21.0f;
constexpr float artist_y = 44.0f;
constexpr float right_pad = 15.0f;
} // namespace layout

/* ------------------------------------------------------------------------- */
/* MPRIS watcher: one background thread shared by every source.              */

struct now_playing {
	bool active = false;
	bool playing = false;
	bool soundcloud = false; /* SoundCloud in mpv rather than Spotify */
	QString title;
	QString artist;
	QImage art; /* premultiplied ARGB32 */
};

static size_t curl_write(char *ptr, size_t size, size_t n, void *userdata)
{
	auto out = static_cast<std::vector<char> *>(userdata);
	/* gives up, as album covers are well under 1 MB */
	if (out->size() + size * n > 10 * 1024 * 1024)
		return 0;
	out->insert(out->end(), ptr, ptr + size * n);
	return size * n;
}

static std::vector<char> http_get(const QString &url)
{
	std::vector<char> body;
	CURL *curl = curl_easy_init();
	if (!curl)
		return body;
	QByteArray u = url.toUtf8();
	curl_easy_setopt(curl, CURLOPT_URL, u.constData());
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
	CURLcode rc = curl_easy_perform(curl);
	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	curl_easy_cleanup(curl);
	if (rc != CURLE_OK || status >= 400)
		body.clear();
	return body;
}

static QImage load_art(const QString &url_in)
{
	QString url = url_in;
	/* Older Spotify clients report open.spotify.com/image/..., which only redirects to a page. */
	url.replace(QStringLiteral("https://open.spotify.com/image/"), QStringLiteral("https://i.scdn.co/image/"));

	QImage img;
	if (url.startsWith(QStringLiteral("file://"))) {
		img.load(QUrl::fromPercentEncoding(url.mid(7).toUtf8()));
	} else if (url.startsWith(QStringLiteral("http"))) {
		std::vector<char> body = http_get(url);
		if (!body.empty())
			img.loadFromData(reinterpret_cast<const uchar *>(body.data()), (int)body.size());
	}
	if (img.isNull())
		return {};
	return img.convertToFormat(QImage::Format_ARGB32_Premultiplied);
}

/* a{sv} values can arrive either unpacked or still as a QDBusArgument. */
static QVariantMap to_map(const QVariant &v)
{
	if (v.canConvert<QDBusArgument>()) {
		QVariantMap m;
		v.value<QDBusArgument>() >> m;
		return m;
	}
	return v.toMap();
}

static QStringList to_strings(const QVariant &v)
{
	if (v.canConvert<QDBusArgument>()) {
		QStringList l;
		v.value<QDBusArgument>() >> l;
		return l;
	}
	if (v.typeId() == QMetaType::QString)
		return {v.toString()};
	return v.toStringList();
}

/* SoundCloud's oEmbed endpoint gives the cover art (mpv knows nothing about it) and a cleaner
 * title/uploader than yt-dlp's. Its title reads "<track> by <uploader>". */
struct soundcloud_info {
	QString title, artist, art_url;
};

static soundcloud_info soundcloud_lookup(const QString &track_url)
{
	soundcloud_info info;
	QString q = QStringLiteral("https://soundcloud.com/oembed?format=json&url=") +
		    QString::fromUtf8(QUrl::toPercentEncoding(track_url));
	std::vector<char> body = http_get(q);
	if (body.empty())
		return info;
	QJsonObject o = QJsonDocument::fromJson(QByteArray(body.data(), (qsizetype)body.size())).object();
	info.artist = o.value(QStringLiteral("author_name")).toString();
	info.title = o.value(QStringLiteral("title")).toString();
	QString suffix = QStringLiteral(" by ") + info.artist;
	if (!info.artist.isEmpty() && info.title.endsWith(suffix))
		info.title.chop(suffix.size());
	info.art_url = o.value(QStringLiteral("thumbnail_url")).toString();
	return info;
}

enum class player_kind { none, spotify, soundcloud };

/* Which kind of player an MPRIS name is: native Spotify, the Spotify web app in its own Helium
 * profile (spotify-web), or mpv (mpv-mpris). Chromium-based browsers register
 * org.mpris.MediaPlayer2.chromium.instance<pid>, so the pid's command line tells them apart. */
static player_kind classify(const QString &name)
{
	static const QString prefix = QStringLiteral("org.mpris.MediaPlayer2.");
	if (!name.startsWith(prefix))
		return player_kind::none;
	const QString rest = name.mid(prefix.size());
	if (rest.startsWith(QStringLiteral("spotify")))
		return player_kind::spotify;
	if (rest == QStringLiteral("mpv") || rest.startsWith(QStringLiteral("mpv.")))
		return player_kind::soundcloud; /* only counted while it plays a SoundCloud URL */
	const QString inst = QStringLiteral(".instance");
	int at = rest.indexOf(inst);
	if (at > 0) {
		QString pid = rest.mid(at + inst.size());
		QFile f(QStringLiteral("/proc/") + pid + QStringLiteral("/cmdline"));
		if (f.open(QIODevice::ReadOnly)) {
			QByteArray cmd = f.readAll();
			if (cmd.contains("open.spotify.com") || cmd.contains("spotify-helium"))
				return player_kind::spotify;
		}
	}
	return player_kind::none;
}

class media_watcher {
public:
	static media_watcher &get()
	{
		static media_watcher instance;
		return instance;
	}

	void acquire()
	{
		std::lock_guard<std::mutex> lock(life_mutex);
		if (refs++ == 0) {
			stopping = false;
			thread = std::thread(&media_watcher::run, this);
		}
	}

	void release()
	{
		std::lock_guard<std::mutex> lock(life_mutex);
		if (refs > 0 && --refs == 0)
			stop();
	}

	void shutdown()
	{
		std::lock_guard<std::mutex> lock(life_mutex);
		refs = 0;
		stop();
	}

	uint64_t version() const { return ver.load(); }

	uint64_t snapshot(now_playing &out)
	{
		std::lock_guard<std::mutex> lock(state_mutex);
		out = state;
		return ver.load();
	}

private:
	std::mutex life_mutex;
	int refs = 0;
	std::thread thread;

	std::mutex wait_mutex;
	std::condition_variable wake;
	bool stopping = false;

	std::mutex state_mutex;
	now_playing state;
	std::atomic<uint64_t> ver{1};

	void stop()
	{
		{
			std::lock_guard<std::mutex> lock(wait_mutex);
			stopping = true;
		}
		wake.notify_all();
		if (thread.joinable())
			thread.join();
	}

	void publish(now_playing &&np, bool art_updated)
	{
		std::lock_guard<std::mutex> lock(state_mutex);
		if (!art_updated)
			np.art = state.art;
		bool changed = (art_updated && np.art != state.art) || np.active != state.active ||
			       np.playing != state.playing || np.soundcloud != state.soundcloud || np.title != state.title || np.artist != state.artist;
		state = std::move(np);
		if (changed)
			ver++;
	}

	/* poll-thread state */
	QString last_track, last_art_url;
	QString current;                /* MPRIS name shown last */
	QStringList playing_order;      /* names that are playing, oldest first */
	QString sc_url;                 /* SoundCloud URL the oEmbed lookup below is for */
	soundcloud_info sc_info;

	void run()
	{
		for (;;) {
			poll();
			std::unique_lock<std::mutex> lock(wait_mutex);
			if (wake.wait_for(lock, std::chrono::milliseconds(500), [this] { return stopping; }))
				break;
		}
	}

	struct candidate {
		QString name;
		player_kind kind;
		bool playing;
		QVariantMap md;
	};

	void poll()
	{
		QDBusConnection bus = QDBusConnection::sessionBus();
		std::vector<candidate> found;
		if (bus.isConnected() && bus.interface()) {
			const QStringList names = bus.interface()->registeredServiceNames().value();
			for (const QString &n : names) {
				player_kind kind = classify(n);
				if (kind == player_kind::none)
					continue;
				QDBusInterface props(n, QStringLiteral("/org/mpris/MediaPlayer2"),
						     QStringLiteral("org.freedesktop.DBus.Properties"), bus);
				props.setTimeout(1000);
				QDBusReply<QVariantMap> reply = props.call(
					QStringLiteral("GetAll"), QStringLiteral("org.mpris.MediaPlayer2.Player"));
				if (!reply.isValid())
					continue;
				const QVariantMap all = reply.value();
				candidate c{n, kind,
					    all.value(QStringLiteral("PlaybackStatus")).toString() ==
						    QStringLiteral("Playing"),
					    to_map(all.value(QStringLiteral("Metadata")))};
				if (kind == player_kind::soundcloud &&
				    !c.md.value(QStringLiteral("xesam:url")).toString().contains(QStringLiteral("soundcloud.com")))
					continue; /* mpv playing something else */
				found.push_back(std::move(c));
			}
		}

		/* Whichever player started playing most recently wins; with nothing playing, keep
		 * showing the last one (paused), else prefer Spotify. */
		QStringList still;
		for (const QString &n : playing_order)
			for (const candidate &c : found)
				if (c.name == n && c.playing)
					still.append(n);
		for (const candidate &c : found)
			if (c.playing && !still.contains(c.name))
				still.append(c.name);
		playing_order = still;

		const candidate *pick = nullptr;
		auto by_name = [&](const QString &n) -> const candidate * {
			for (const candidate &c : found)
				if (c.name == n)
					return &c;
			return nullptr;
		};
		if (!playing_order.isEmpty())
			pick = by_name(playing_order.last());
		if (!pick)
			pick = by_name(current);
		for (const candidate &c : found)
			if (!pick && c.kind == player_kind::spotify)
				pick = &c;
		if (!pick && !found.empty())
			pick = &found.front();

		now_playing np;
		if (!pick) {
			current.clear();
			last_track.clear();
			last_art_url.clear();
			publish(std::move(np), true);
			return;
		}
		current = pick->name;
		np.active = true;
		np.playing = pick->playing;
		np.soundcloud = pick->kind == player_kind::soundcloud;
		np.title = pick->md.value(QStringLiteral("xesam:title")).toString();
		np.artist = to_strings(pick->md.value(QStringLiteral("xesam:artist"))).join(QStringLiteral(", "));
		QString art_url = pick->md.value(QStringLiteral("mpris:artUrl")).toString();

		if (np.soundcloud) {
			const QString url = pick->md.value(QStringLiteral("xesam:url")).toString();
			if (url != sc_url) {
				sc_url = url;
				sc_info = soundcloud_lookup(url);
			}
			if (!sc_info.title.isEmpty())
				np.title = sc_info.title;
			if (!sc_info.artist.isEmpty())
				np.artist = sc_info.artist;
			if (!sc_info.art_url.isEmpty())
				art_url = sc_info.art_url;
		}

		QString track = pick->name + QChar(0x1f) + np.title + QChar(0x1f) + np.artist;
		bool art_updated = false;
		/* Unlike Windows thumbnails, the art URL changes along with the track, so fetch
		 * whenever it changes. */
		if (track != last_track || art_url != last_art_url) {
			last_track = track;
			last_art_url = art_url;
			np.art = art_url.isEmpty() ? QImage() : load_art(art_url);
			art_updated = true;
		}
		publish(std::move(np), art_updated);
	}
};

/* ------------------------------------------------------------------------- */
/* Source                                                                    */

struct now_playing_source {
	obs_source_t *source;

	std::mutex mutex;
	/* settings */
	int width = 384;
	float scale = 1.0f;
	QString title_font, artist_font;
	float title_size = 15.0f, artist_size = 13.0f;
	uint32_t title_color = 0, artist_color = 0, bg_color = 0;
	int bg_radius = 0, art_radius = 4;
	bool hide_paused = false, hide_closed = true;
	int opacity = 100;

	uint64_t seen_version = 0;
	bool dirty = true;

	/* composed frame, waiting for upload on the graphics thread */
	std::vector<uint8_t> pixels;
	uint32_t cx = 0, cy = 0;
	bool upload = false;

	gs_texture_t *texture = nullptr;
	uint32_t tex_cx = 0, tex_cy = 0;
};

/* OBS colours are 0xAABBGGRR. */
static QColor obs_to_qcolor(uint32_t c, bool force_opaque)
{
	int a = force_opaque ? 255 : (int)(c >> 24);
	return QColor((int)(c & 0xFF), (int)((c >> 8) & 0xFF), (int)((c >> 16) & 0xFF), a);
}

/* "Noto Sans SemiBold" / "Segoe UI Semibold" → family + weight, as fontconfig matches
 * families, not style names. */
static QFont make_font(const QString &face, float px)
{
	static const struct {
		const char *suffix;
		QFont::Weight weight;
	} weights[] = {
		{" semibold", QFont::DemiBold}, {" demibold", QFont::DemiBold}, {" extrabold", QFont::ExtraBold},
		{" bold", QFont::Bold},         {" medium", QFont::Medium},     {" light", QFont::Light},
		{" black", QFont::Black},       {" regular", QFont::Normal},
	};
	QString family = face.trimmed();
	QFont::Weight weight = QFont::Normal;
	for (const auto &w : weights) {
		QString s = QString::fromLatin1(w.suffix);
		if (family.endsWith(s, Qt::CaseInsensitive)) {
			family.chop(s.size());
			weight = w.weight;
			break;
		}
	}
	QFont f(family.isEmpty() ? QStringLiteral("sans-serif") : family);
	f.setWeight(weight);
	f.setPixelSize(std::max(1, (int)std::lround(px)));
	f.setHintingPreference(QFont::PreferNoHinting);
	f.setStyleStrategy(QFont::PreferAntialias);
	return f;
}

static QPainterPath rounded_rect(float x, float y, float w, float h, float r)
{
	QPainterPath path;
	r = std::min(r, std::min(w, h) / 2.0f);
	if (r <= 0.0f)
		path.addRect(QRectF(x, y, w, h));
	else
		path.addRoundedRect(QRectF(x, y, w, h), r, r);
	return path;
}

static void draw_text(QPainter &p, const QString &text, const QString &face, float size, uint32_t color, float x,
		      float y, float w)
{
	if (text.isEmpty() || w <= 0.0f)
		return;
	QFont font = make_font(face, size);
	p.setFont(font);
	QFontMetricsF fm(font);
	QString shown = fm.elidedText(text, Qt::ElideRight, w);
	p.setPen(obs_to_qcolor(color, true));
	/* GDI+'s typographic layout puts the top of the em box at y; match that with the ascent. */
	p.drawText(QPointF(x, y + fm.ascent()), shown);
}

static void compose(now_playing_source *s, const now_playing &np)
{
	const float scale = s->scale;
	const float width = (float)s->width;
	const uint32_t cx = (uint32_t)std::ceil(width * scale);
	const uint32_t cy = (uint32_t)std::ceil(layout::height * scale);

	QImage img((int)cx, (int)cy, QImage::Format_ARGB32_Premultiplied);
	img.fill(Qt::transparent);
	{
		QPainter p(&img);
		p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform | QPainter::TextAntialiasing);

		bool visible = np.active ? !(s->hide_paused && !np.playing) : !s->hide_closed;
		if (visible) {
			/* background */
			p.fillPath(rounded_rect(0.0f, 0.0f, width * scale, layout::height * scale, s->bg_radius * scale),
				   obs_to_qcolor(s->bg_color, false));

			/* album art */
			const float ax = layout::art_x * scale, ay = layout::art_y * scale;
			const int asz = (int)std::lround(layout::art_size * scale);
			QPainterPath art_path = rounded_rect(ax, ay, (float)asz, (float)asz, s->art_radius * scale);
			if (!np.art.isNull()) {
				QImage sized =
					np.art.scaled(asz, asz, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
				p.save();
				p.setClipPath(art_path);
				p.drawImage(QPointF(ax, ay), sized);
				p.restore();
			} else {
				p.fillPath(art_path, QColor(40, 40, 40));
			}

			/* text */
			p.scale(scale, scale);
			const float text_w = width - layout::text_x - layout::right_pad;
			QString title = np.active ? np.title : QStringLiteral("Spotify");
			QString artist = np.active ? np.artist : QStringLiteral("Not running");
			draw_text(p, title, s->title_font, s->title_size, s->title_color, layout::text_x,
				  layout::title_y, text_w);
			float artist_w = text_w;
			if (np.active && np.soundcloud) {
				/* "SoundCloud" in its orange, right-aligned on the artist line */
				const QString label = QStringLiteral("SoundCloud");
				QFont lf = make_font(s->artist_font, s->artist_size);
				const float lw = (float)QFontMetricsF(lf).horizontalAdvance(label);
				const float lx = layout::text_x + text_w - lw;
				draw_text(p, label, s->artist_font, s->artist_size, 0xFF0055FF, lx, layout::artist_y,
					  lw + 1.0f);
				artist_w = std::max(0.0f, text_w - lw - 10.0f);
			}
			draw_text(p, artist, s->artist_font, s->artist_size, s->artist_color, layout::text_x,
				  layout::artist_y, artist_w);
		}
	}

	/* ARGB32 premultiplied is B,G,R,A in memory on little-endian: GS_BGRA as-is. */
	s->pixels.resize((size_t)cx * cy * 4);
	for (uint32_t y = 0; y < cy; y++)
		memcpy(s->pixels.data() + (size_t)y * cx * 4, img.constScanLine((int)y), (size_t)cx * 4);

	/* whole-overlay opacity: the frame is premultiplied, so scale every channel */
	if (s->opacity < 100) {
		const uint32_t k = (uint32_t)std::clamp(s->opacity, 0, 100) * 255 / 100;
		for (uint8_t &b : s->pixels)
			b = (uint8_t)((b * k + 127) / 255);
	}

	s->cx = cx;
	s->cy = cy;
	s->upload = true;
}

static const char *np_get_name(void *)
{
	return obs_module_text("SpotifyNowPlaying");
}

/* Keeps to the same limits as the properties window. Someone else's scene collection can have any
 * number in it, and OBS crashes if this has to draw a picture that's far too big. */
static float limited(obs_data_t *settings, const char *name, double min, double max)
{
	return (float)std::clamp(obs_data_get_double(settings, name), min, max);
}

static void np_update(void *data, obs_data_t *settings)
{
	auto s = static_cast<now_playing_source *>(data);
	std::lock_guard<std::mutex> lock(s->mutex);
	s->width = (int)limited(settings, "width", 200, 1200);
	s->scale = limited(settings, "scale", 0.25, 6.0);
	s->title_font = QString::fromUtf8(obs_data_get_string(settings, "title_font"));
	s->title_size = limited(settings, "title_size", 6.0, 72.0);
	s->title_color = (uint32_t)obs_data_get_int(settings, "title_color");
	s->artist_font = QString::fromUtf8(obs_data_get_string(settings, "artist_font"));
	s->artist_size = limited(settings, "artist_size", 6.0, 72.0);
	s->artist_color = (uint32_t)obs_data_get_int(settings, "artist_color");
	s->bg_color = (uint32_t)obs_data_get_int(settings, "bg_color");
	s->bg_radius = (int)limited(settings, "bg_radius", 0, 42);
	s->art_radius = (int)limited(settings, "art_radius", 0, 28);
	s->hide_paused = obs_data_get_bool(settings, "hide_paused");
	s->hide_closed = obs_data_get_bool(settings, "hide_closed");
	s->opacity = (int)obs_data_get_int(settings, "opacity");
	s->dirty = true;
}

static void *np_create(obs_data_t *settings, obs_source_t *source)
{
	auto s = new now_playing_source();
	s->source = source;
	np_update(s, settings);
	media_watcher::get().acquire();
	return s;
}

static void np_destroy(void *data)
{
	auto s = static_cast<now_playing_source *>(data);
	media_watcher::get().release();
	obs_enter_graphics();
	gs_texture_destroy(s->texture);
	obs_leave_graphics();
	delete s;
}

static void np_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "width", 384);
	obs_data_set_default_double(settings, "scale", 1.0);
	/* KDE's default UI font; Segoe UI isn't on Linux. */
	obs_data_set_default_string(settings, "title_font", "Noto Sans SemiBold");
	obs_data_set_default_double(settings, "title_size", 15.0);
	obs_data_set_default_int(settings, "title_color", 0xFFFFFFFF);
	obs_data_set_default_string(settings, "artist_font", "Noto Sans SemiBold");
	obs_data_set_default_double(settings, "artist_size", 13.0);
	obs_data_set_default_int(settings, "artist_color", 0xFFB3B3B3);
	obs_data_set_default_int(settings, "bg_color", 0xFF000000);
	obs_data_set_default_int(settings, "bg_radius", 0);
	obs_data_set_default_int(settings, "art_radius", 4);
	obs_data_set_default_bool(settings, "hide_paused", false);
	obs_data_set_default_bool(settings, "hide_closed", true);
	obs_data_set_default_int(settings, "opacity", 100);
}

static obs_properties_t *np_properties(void *)
{
	obs_properties_t *p = obs_properties_create();
	obs_properties_add_int_slider(p, "width", obs_module_text("Width"), 200, 1200, 1);
	obs_properties_add_float_slider(p, "scale", obs_module_text("Scale"), 0.25, 6.0, 0.01);
	obs_property_t *op = obs_properties_add_int_slider(p, "opacity", obs_module_text("Opacity"), 0, 100, 1);
	obs_property_int_set_suffix(op, "%");
	obs_properties_add_text(p, "title_font", obs_module_text("TitleFont"), OBS_TEXT_DEFAULT);
	obs_properties_add_float(p, "title_size", obs_module_text("TitleSize"), 6.0, 72.0, 0.5);
	obs_properties_add_color(p, "title_color", obs_module_text("TitleColor"));
	obs_properties_add_text(p, "artist_font", obs_module_text("ArtistFont"), OBS_TEXT_DEFAULT);
	obs_properties_add_float(p, "artist_size", obs_module_text("ArtistSize"), 6.0, 72.0, 0.5);
	obs_properties_add_color(p, "artist_color", obs_module_text("ArtistColor"));
	obs_properties_add_color_alpha(p, "bg_color", obs_module_text("BackgroundColor"));
	obs_properties_add_int(p, "bg_radius", obs_module_text("BackgroundRadius"), 0, 42, 1);
	obs_properties_add_int(p, "art_radius", obs_module_text("ArtRadius"), 0, 28, 1);
	obs_properties_add_bool(p, "hide_paused", obs_module_text("HidePaused"));
	obs_properties_add_bool(p, "hide_closed", obs_module_text("HideClosed"));
	return p;
}

static uint32_t np_width(void *data)
{
	auto s = static_cast<now_playing_source *>(data);
	std::lock_guard<std::mutex> lock(s->mutex);
	return (uint32_t)std::ceil(s->width * s->scale);
}

static uint32_t np_height(void *data)
{
	auto s = static_cast<now_playing_source *>(data);
	std::lock_guard<std::mutex> lock(s->mutex);
	return (uint32_t)std::ceil(layout::height * s->scale);
}

static void np_tick(void *data, float)
{
	auto s = static_cast<now_playing_source *>(data);
	auto &watcher = media_watcher::get();

	std::lock_guard<std::mutex> lock(s->mutex);
	if (!s->dirty && watcher.version() == s->seen_version)
		return;

	now_playing np;
	s->seen_version = watcher.snapshot(np);
	s->dirty = false;
	compose(s, np);
}

static void np_render(void *data, gs_effect_t *effect)
{
	auto s = static_cast<now_playing_source *>(data);
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		if (s->upload) {
			const uint8_t *frame = s->pixels.data();
			if (!s->texture || s->tex_cx != s->cx || s->tex_cy != s->cy) {
				gs_texture_destroy(s->texture);
				s->texture = gs_texture_create(s->cx, s->cy, GS_BGRA, 1, &frame, GS_DYNAMIC);
				s->tex_cx = s->cx;
				s->tex_cy = s->cy;
			} else {
				gs_texture_set_image(s->texture, frame, s->cx * 4, false);
			}
			s->upload = false;
		}
	}
	if (!s->texture)
		return;

	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect, "image"), s->texture);
	gs_draw_sprite(s->texture, 0, s->tex_cx, s->tex_cy);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(previous);
}

/* ------------------------------------------------------------------------- */

extern "C" void now_playing_load(void)
{
	curl_global_init(CURL_GLOBAL_DEFAULT);

	obs_source_info info = {};
	info.id = "spotify_now_playing";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
	info.icon_type = OBS_ICON_TYPE_MEDIA;
	info.get_name = np_get_name;
	info.create = np_create;
	info.destroy = np_destroy;
	info.update = np_update;
	info.get_defaults = np_defaults;
	info.get_properties = np_properties;
	info.get_width = np_width;
	info.get_height = np_height;
	info.video_tick = np_tick;
	info.video_render = np_render;
	obs_register_source(&info);
}

extern "C" void now_playing_unload(void)
{
	media_watcher::get().shutdown();
	curl_global_cleanup();
}
