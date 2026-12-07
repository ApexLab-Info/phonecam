// PhoneCam: fuente de vídeo de OBS que recibe H.264/HEVC por TCP desde la app Android.
//
// Flujo:  app (MediaCodec) --TCP--> [hilo de red] --> libavcodec --> obs_source_output_video
// La fuente es asíncrona y "sin buffer": OBS muestra siempre el último frame recibido.

#include <obs-module.h>
#include <obs-config.h>
#include <util/platform.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "net.h"
#include "protocol.h"
#include "video-decoder.h"

OBS_DECLARE_MODULE()

MODULE_EXPORT const char *obs_module_description(void)
{
	return "PhoneCam: use your Android phone camera as a low-latency OBS source";
}

#define LOG_PREFIX "[phonecam] "
static const char *kSourceId = "phonecam_source";
static const int kDefaultPort = 5600;

// Ajustes que se eligen en OBS y se envían al móvil.
struct stream_settings {
	int codec = pc::kCodecH264;
	int width = 1920;
	int height = 1080;
	int fps = 30;
	int bitrate_kbps = 20000;
};

static bool same_settings(const stream_settings &a, const stream_settings &b)
{
	return a.codec == b.codec && a.width == b.width && a.height == b.height && a.fps == b.fps &&
	       a.bitrate_kbps == b.bitrate_kbps;
}

struct phonecam_source {
	obs_source_t *source = nullptr;
	int port = kDefaultPort;
	std::string token;

	std::mutex cfg_mutex;
	stream_settings cfg;                  // protegido por cfg_mutex
	std::atomic<uint32_t> cfg_version{1}; // sube cada vez que cfg cambia

	std::atomic<bool> running{false};
	std::thread thread;

	// Solo los toca el hilo de red:
	socket_t listen_sock = PC_INVALID_SOCKET;
	uint32_t sent_version = 0; // última versión de cfg enviada al móvil conectado
	bool control_ok = false;   // true tras un HELLO válido
};

// ---------------------------------------------------------------- red

static socket_t create_listener(int port)
{
	// Doble pila (IPv6 + IPv4): `adb reverse` puede conectar por ::1 o 127.0.0.1.
	socket_t s = socket(AF_INET6, SOCK_STREAM, 0);
	if (s != PC_INVALID_SOCKET) {
		int off = 0;
		setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&off), sizeof(off));
#ifndef _WIN32
		int yes = 1;
		setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
#endif
		sockaddr_in6 a6 = {};
		a6.sin6_family = AF_INET6;
		a6.sin6_addr = in6addr_any;
		a6.sin6_port = htons(static_cast<uint16_t>(port));
		if (bind(s, reinterpret_cast<sockaddr *>(&a6), sizeof(a6)) == 0 && listen(s, 2) == 0)
			return s;
		pc_close(s);
	}

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == PC_INVALID_SOCKET)
		return s;
#ifndef _WIN32
	int yes = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
#endif
	sockaddr_in a = {};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	a.sin_port = htons(static_cast<uint16_t>(port));
	if (bind(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0 || listen(s, 2) != 0) {
		pc_close(s);
		return PC_INVALID_SOCKET;
	}
	return s;
}

static bool wait_readable(socket_t s, int timeout_ms)
{
	fd_set rf;
	FD_ZERO(&rf);
	FD_SET(s, &rf);
	timeval tv;
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	return select(static_cast<int>(s) + 1, &rf, nullptr, nullptr, &tv) > 0;
}

static bool send_all(socket_t c, const uint8_t *p, size_t n)
{
	while (n > 0) {
		const int r = send(c, reinterpret_cast<const char *>(p), static_cast<int>(n), PC_SEND_FLAGS);
		if (r <= 0)
			return false;
		p += r;
		n -= static_cast<size_t>(r);
	}
	return true;
}

// Si en OBS han cambiado los ajustes (o el móvil acaba de conectar), se los manda al móvil.
// CONTROL: u8 codec, u8 reservado, u16 ancho, u16 alto, u16 fps, u32 bitrate en kbps.
static bool sync_control(phonecam_source *s, socket_t c)
{
	if (!s->control_ok)
		return true;
	const uint32_t v = s->cfg_version.load();
	if (v == s->sent_version)
		return true;

	stream_settings cfg;
	{
		std::lock_guard<std::mutex> lock(s->cfg_mutex);
		cfg = s->cfg;
	}
	uint8_t b[pc::kHeaderSize + 12] = {};
	b[0] = 'P';
	b[1] = 'C';
	b[2] = pc::kVersion;
	b[3] = pc::kControl;
	pc::wr32(b + 8, 12);
	uint8_t *p = b + pc::kHeaderSize;
	p[0] = static_cast<uint8_t>(cfg.codec);
	pc::wr16(p + 2, static_cast<uint16_t>(cfg.width));
	pc::wr16(p + 4, static_cast<uint16_t>(cfg.height));
	pc::wr16(p + 6, static_cast<uint16_t>(cfg.fps));
	pc::wr32(p + 8, static_cast<uint32_t>(cfg.bitrate_kbps));

	s->sent_version = v;
	blog(LOG_INFO, LOG_PREFIX "sending settings to phone: %dx%d @ %d fps, %d kbps, codec %d", cfg.width,
	     cfg.height, cfg.fps, cfg.bitrate_kbps, cfg.codec);
	return send_all(c, b, sizeof(b));
}

// Lee exactamente len bytes. Devuelve false si: se cae la conexión, hay 5 s sin datos
// (el móvil manda PING cada segundo), se detiene la fuente, o llega una conexión nueva
// (se prefiere la nueva: típico cuando el móvil reconecta y la vieja sigue "viva").
static bool recv_all(phonecam_source *s, socket_t c, uint8_t *buf, size_t len)
{
	size_t got = 0;
	int idle_ms = 0;
	while (got < len && s->running) {
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(c, &rf);
		FD_SET(s->listen_sock, &rf);
		const socket_t hi = (c > s->listen_sock) ? c : s->listen_sock;
		timeval tv;
		tv.tv_sec = 0;
		tv.tv_usec = 200 * 1000;
		const int r = select(static_cast<int>(hi) + 1, &rf, nullptr, nullptr, &tv);
		if (r < 0)
			return false;
		if (r == 0) {
			idle_ms += 200;
			if (idle_ms >= 5000)
				return false;
			if (!sync_control(s, c))
				return false;
			continue;
		}
		if (FD_ISSET(s->listen_sock, &rf))
			return false;
		idle_ms = 0;
		const int n = recv(c, reinterpret_cast<char *>(buf) + got, static_cast<int>(len - got), 0);
		if (n <= 0)
			return false;
		got += static_cast<size_t>(n);
	}
	return got == len;
}

static std::string local_ipv4_list()
{
	std::string out;
	char host[256] = {};
	if (gethostname(host, sizeof(host) - 1) != 0)
		return out;
	addrinfo hints = {};
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo *res = nullptr;
	if (getaddrinfo(host, nullptr, &hints, &res) != 0)
		return out;
	for (addrinfo *p = res; p; p = p->ai_next) {
		char ip[64];
		const auto *sa = reinterpret_cast<const sockaddr_in *>(p->ai_addr);
		if (inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip))) {
			if (!out.empty())
				out += ", ";
			out += ip;
		}
	}
	freeaddrinfo(res);
	return out;
}

// ---------------------------------------------------------------- vídeo → OBS

static void output_frame(phonecam_source *s, const AVFrame *fr)
{
	obs_source_frame f = {};
	f.width = static_cast<uint32_t>(fr->width);
	f.height = static_cast<uint32_t>(fr->height);

	switch (fr->format) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		f.format = VIDEO_FORMAT_I420;
		for (int i = 0; i < 3; i++) {
			f.data[i] = fr->data[i];
			f.linesize[i] = static_cast<uint32_t>(fr->linesize[i]);
		}
		break;
	case AV_PIX_FMT_NV12:
		f.format = VIDEO_FORMAT_NV12;
		for (int i = 0; i < 2; i++) {
			f.data[i] = fr->data[i];
			f.linesize[i] = static_cast<uint32_t>(fr->linesize[i]);
		}
		break;
	default: {
		static bool warned = false;
		if (!warned) {
			blog(LOG_WARNING, LOG_PREFIX "unsupported pixel format %d (only 8-bit 4:2:0)", fr->format);
			warned = true;
		}
		return;
	}
	}

	const bool full = fr->color_range == AVCOL_RANGE_JPEG || fr->format == AV_PIX_FMT_YUVJ420P;
	video_colorspace cs;
	if (fr->colorspace == AVCOL_SPC_BT709)
		cs = VIDEO_CS_709;
	else if (fr->colorspace == AVCOL_SPC_BT470BG || fr->colorspace == AVCOL_SPC_SMPTE170M)
		cs = VIDEO_CS_601;
	else
		cs = (fr->height >= 720) ? VIDEO_CS_709 : VIDEO_CS_601;

	f.full_range = full;
	const video_range_type range = full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 30
	video_format_get_parameters_for_format(cs, range, f.format, f.color_matrix, f.color_range_min,
					       f.color_range_max);
#else
	video_format_get_parameters(cs, range, f.color_matrix, f.color_range_min, f.color_range_max);
#endif

	f.timestamp = os_gettime_ns(); // la fuente es "unbuffered": OBS ignora el timestamp
	obs_source_output_video(s->source, &f);
}

// ---------------------------------------------------------------- sesión con el móvil

static bool hello_ok(const phonecam_source *s, const std::vector<uint8_t> &payload, std::string &device)
{
	const std::string txt(payload.begin(), payload.end());
	const size_t nl = txt.find('\n');
	const std::string token = txt.substr(0, nl);
	device = (nl == std::string::npos) ? "" : txt.substr(nl + 1);
	return s->token.empty() || token == s->token;
}

static void handle_client(phonecam_source *s, socket_t c)
{
	int one = 1;
	setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
	int rcvbuf = 1 << 20;
	setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&rcvbuf), sizeof(rcvbuf));

	VideoDecoder dec;
	std::vector<uint8_t> payload;
	uint8_t hb[pc::kHeaderSize];
	bool greeted = false;
	s->control_ok = false;
	s->sent_version = 0;

	while (s->running) {
		if (!sync_control(s, c))
			break;
		if (!recv_all(s, c, hb, sizeof(hb)))
			break;
		pc::Header h;
		if (!pc::parse_header(hb, h)) {
			blog(LOG_WARNING, LOG_PREFIX "invalid packet header, dropping connection");
			break;
		}
		payload.resize(h.length);
		if (h.length > 0 && !recv_all(s, c, payload.data(), h.length))
			break;

		if (!greeted) {
			std::string device;
			if (h.type != pc::kHello || !hello_ok(s, payload, device)) {
				blog(LOG_WARNING, LOG_PREFIX "rejected connection (bad HELLO or token)");
				break;
			}
			blog(LOG_INFO, LOG_PREFIX "phone connected: %s", device.c_str());
			greeted = true;
			s->control_ok = true; // a partir de aquí se le envían los ajustes de OBS
			continue;
		}

		switch (h.type) {
		case pc::kConfig: {
			if (payload.size() < 8)
				break;
			const int codec = payload[0];
			const int w = pc::rd16(&payload[2]);
			const int hgt = pc::rd16(&payload[4]);
			const int fps = pc::rd16(&payload[6]);
			if (!dec.open(codec, payload.data() + 8, payload.size() - 8)) {
				blog(LOG_ERROR, LOG_PREFIX "cannot open decoder (codec %d)", codec);
				break;
			}
			blog(LOG_INFO, LOG_PREFIX "stream: codec=%d %dx%d @ %d fps", codec, w, hgt, fps);
			break;
		}
		case pc::kVideo:
			if (dec.is_open())
				dec.decode(payload.data(), payload.size(),
					   [s](const AVFrame *fr) { output_frame(s, fr); });
			break;
		default: // kPing y tipos futuros: se ignoran
			break;
		}
	}
	blog(LOG_INFO, LOG_PREFIX "phone disconnected");
}

static void server_thread(phonecam_source *s)
{
	bool warned = false;
	while (s->running) {
		s->listen_sock = create_listener(s->port);
		if (s->listen_sock != PC_INVALID_SOCKET)
			break;
		if (!warned) {
			blog(LOG_WARNING, LOG_PREFIX "cannot listen on port %d (in use?), retrying...", s->port);
			warned = true;
		}
		os_sleep_ms(1000);
	}
	if (!s->running)
		return;
	blog(LOG_INFO, LOG_PREFIX "listening on TCP port %d", s->port);

	while (s->running) {
		if (!wait_readable(s->listen_sock, 300))
			continue;
		const socket_t c = accept(s->listen_sock, nullptr, nullptr);
		if (c == PC_INVALID_SOCKET)
			continue;
		handle_client(s, c);
		pc_close(c);
		obs_source_output_video(s->source, nullptr); // limpia el último frame al desconectar
	}
	pc_close(s->listen_sock);
	s->listen_sock = PC_INVALID_SOCKET;
}

static void start_server(phonecam_source *s)
{
	s->running = true;
	s->thread = std::thread(server_thread, s);
}

static void stop_server(phonecam_source *s)
{
	s->running = false;
	if (s->thread.joinable())
		s->thread.join();
}

// ---------------------------------------------------------------- API de fuente de OBS

static const char *pc_get_name(void *)
{
	return "PhoneCam (Android camera)";
}

static void pc_update(void *data, obs_data_t *settings)
{
	auto *s = static_cast<phonecam_source *>(data);
	const int port = static_cast<int>(obs_data_get_int(settings, "port"));
	const std::string token = obs_data_get_string(settings, "token");

	// Ajustes de transmisión (se aplican en caliente: no hace falta reiniciar la escucha).
	stream_settings cfg;
	int w = 0, h = 0;
	const char *res = obs_data_get_string(settings, "resolution");
	if (res && sscanf(res, "%dx%d", &w, &h) == 2 && w >= 320 && w <= 7680 && h >= 240 && h <= 4320) {
		cfg.width = w;
		cfg.height = h;
	}
	const int fps = static_cast<int>(obs_data_get_int(settings, "fps"));
	if (fps >= 1 && fps <= 120)
		cfg.fps = fps;
	const int codec = static_cast<int>(obs_data_get_int(settings, "codec"));
	if (codec == pc::kCodecH264 || codec == pc::kCodecHevc)
		cfg.codec = codec;
	const int mbps = static_cast<int>(obs_data_get_int(settings, "bitrate"));
	if (mbps >= 1 && mbps <= 200)
		cfg.bitrate_kbps = mbps * 1000;
	{
		std::lock_guard<std::mutex> lock(s->cfg_mutex);
		if (!same_settings(s->cfg, cfg)) {
			s->cfg = cfg;
			s->cfg_version++;
		}
	}

	if (s->running && port == s->port && token == s->token)
		return;
	stop_server(s);
	s->port = port;
	s->token = token;
	start_server(s);
}

static void *pc_create(obs_data_t *settings, obs_source_t *source)
{
	auto *s = new phonecam_source();
	s->source = source;
	obs_source_set_async_unbuffered(source, true); // mínima latencia: muestra el último frame ya
	pc_update(s, settings);
	return s;
}

static void pc_destroy(void *data)
{
	auto *s = static_cast<phonecam_source *>(data);
	stop_server(s);
	delete s;
}

static void pc_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "port", kDefaultPort);
	obs_data_set_default_string(settings, "token", "");
	obs_data_set_default_string(settings, "resolution", "1920x1080");
	obs_data_set_default_int(settings, "fps", 30);
	obs_data_set_default_int(settings, "codec", pc::kCodecH264);
	obs_data_set_default_int(settings, "bitrate", 20);
}

static obs_properties_t *pc_properties(void *data)
{
	auto *s = static_cast<phonecam_source *>(data);
	obs_properties_t *p = obs_properties_create();

	std::string info = "Listening on TCP port " + std::to_string(s ? s->port : kDefaultPort) +
			   ". In the phone app enter this PC's IP: ";
	const std::string ips = local_ipv4_list();
	info += ips.empty() ? "(run ipconfig)" : ips;
	info += "  |  USB: run tools/usb-connect.bat";
	obs_properties_add_text(p, "info", info.c_str(), OBS_TEXT_INFO);

	obs_properties_add_int(p, "port", "Port", 1024, 65535, 1);
	obs_properties_add_text(p, "token", "Pairing token (optional)", OBS_TEXT_DEFAULT);

	// Ajustes de la cámara del móvil: se envían al móvil nada más cambiarlos.
	obs_property_t *res = obs_properties_add_list(p, "resolution", "Resolution", OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_STRING);
	for (const char *r : {"1280x720", "1920x1080", "2560x1440", "3840x2160"})
		obs_property_list_add_string(res, r, r);

	obs_property_t *fps = obs_properties_add_list(p, "fps", "Frame rate", OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_INT);
	for (int f : {24, 30, 60}) {
		char label[16];
		snprintf(label, sizeof(label), "%d fps", f);
		obs_property_list_add_int(fps, label, f);
	}

	obs_property_t *codec = obs_properties_add_list(p, "codec", "Codec", OBS_COMBO_TYPE_LIST,
							OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(codec, "H.264 (most compatible)", pc::kCodecH264);
	obs_property_list_add_int(codec, "HEVC / H.265 (about half the bitrate, more PC load)", pc::kCodecHevc);

	obs_properties_add_int_slider(p, "bitrate", "Bitrate (Mbps)", 2, 100, 1);
	return p;
}

// ---------------------------------------------------------------- módulo

static obs_source_info phonecam_info = {};

bool obs_module_load(void)
{
#ifdef _WIN32
	WSADATA wsa;
	WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
	phonecam_info.id = kSourceId;
	phonecam_info.type = OBS_SOURCE_TYPE_INPUT;
	phonecam_info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	phonecam_info.icon_type = OBS_ICON_TYPE_CAMERA;
	phonecam_info.get_name = pc_get_name;
	phonecam_info.create = pc_create;
	phonecam_info.destroy = pc_destroy;
	phonecam_info.update = pc_update;
	phonecam_info.get_defaults = pc_defaults;
	phonecam_info.get_properties = pc_properties;
	obs_register_source(&phonecam_info);
	blog(LOG_INFO, LOG_PREFIX "plugin loaded");
	return true;
}

void obs_module_unload(void)
{
#ifdef _WIN32
	WSACleanup();
#endif
}
