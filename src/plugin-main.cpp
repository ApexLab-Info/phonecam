// PhoneCam: fuente de vídeo de OBS que recibe H.264/HEVC por TCP desde la app Android.
//
// Flujo:  app (MediaCodec) --TCP--> [hilo de red] --cola--> [hilo de decodificación] --> OBS
// La fuente es asíncrona y "sin buffer": OBS muestra siempre el último frame recibido.
// Por el mismo socket, el plugin le manda al móvil los ajustes elegidos en OBS (CONTROL).

#include <obs-module.h>
#include <obs-config.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "decode-worker.h"
#include "net.h"
#include "protocol.h"

OBS_DECLARE_MODULE()

MODULE_EXPORT const char *obs_module_description(void)
{
	return "PhoneCam: use your Android phone camera as a low-latency OBS source";
}

#define LOG_PREFIX "[phonecam] "
static const char *kSourceId = "phonecam_source";
static const int kDefaultPort = 5600;

// Ajustes que se eligen en OBS. Los primeros se envían al móvil; los dos últimos son solo del PC.
struct stream_settings {
	int codec = pc::kCodecH264;
	int width = 1920;
	int height = 1080;
	int fps = 30;
	int bitrate_kbps = 20000;

	std::string camera_id; // "" = automática (cámara trasera principal)
	int zoom_x10 = 10;     // 10 = 1.0x
	bool stabilization = false;
	int exposure = 0; // pasos de compensación (normalmente 1/3 EV)
	int keyint_s = 1;
	bool vbr = false;

	bool hw_decode = true; // decodificar en la GPU
	int backlog_ms = 100;  // atraso máximo tolerado en la cola de decodificación
};

static bool same_settings(const stream_settings &a, const stream_settings &b)
{
	return a.codec == b.codec && a.width == b.width && a.height == b.height && a.fps == b.fps &&
	       a.bitrate_kbps == b.bitrate_kbps && a.camera_id == b.camera_id && a.zoom_x10 == b.zoom_x10 &&
	       a.stabilization == b.stabilization && a.exposure == b.exposure && a.keyint_s == b.keyint_s &&
	       a.vbr == b.vbr && a.hw_decode == b.hw_decode && a.backlog_ms == b.backlog_ms;
}

struct phonecam_source {
	obs_source_t *source = nullptr;
	int port = kDefaultPort;
	std::string token;

	std::mutex cfg_mutex;
	stream_settings cfg;                  // protegido por cfg_mutex
	std::atomic<uint32_t> cfg_version{1}; // sube cada vez que cfg cambia

	std::mutex cams_mutex;
	std::vector<std::pair<std::string, std::string>> cams; // (id, etiqueta) que informa el móvil

	std::atomic<bool> running{false};
	std::thread thread;

	// Solo los toca el hilo de red:
	socket_t listen_sock = PC_INVALID_SOCKET;
	uint32_t sent_version = 0; // última versión de cfg enviada al móvil conectado
	bool control_ok = false;   // true tras un HELLO válido
	DecodeWorker *worker = nullptr;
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

static void write_header(uint8_t *b, uint8_t type, uint32_t length)
{
	memset(b, 0, pc::kHeaderSize);
	b[0] = 'P';
	b[1] = 'C';
	b[2] = pc::kVersion;
	b[3] = type;
	pc::wr32(b + 8, length);
}

// CONTROL: u8 codec, u8 0, u16 ancho, u16 alto, u16 fps, u32 bitrate (kbps),
//          u8 keyframe cada N s, u8 flags (bit0 estabilización, bit1 VBR), i8 exposición,
//          u8 zoom x10, u8 longitud del id de cámara + id (ASCII).
static std::vector<uint8_t> build_control(const stream_settings &cfg)
{
	const size_t cam_len = std::min<size_t>(cfg.camera_id.size(), 64);
	const size_t payload_len = 17 + cam_len;
	std::vector<uint8_t> b(pc::kHeaderSize + payload_len, 0);
	write_header(b.data(), pc::kControl, static_cast<uint32_t>(payload_len));
	uint8_t *p = b.data() + pc::kHeaderSize;
	p[0] = static_cast<uint8_t>(cfg.codec);
	pc::wr16(p + 2, static_cast<uint16_t>(cfg.width));
	pc::wr16(p + 4, static_cast<uint16_t>(cfg.height));
	pc::wr16(p + 6, static_cast<uint16_t>(cfg.fps));
	pc::wr32(p + 8, static_cast<uint32_t>(cfg.bitrate_kbps));
	p[12] = static_cast<uint8_t>(cfg.keyint_s);
	p[13] = static_cast<uint8_t>((cfg.stabilization ? 1 : 0) | (cfg.vbr ? 2 : 0));
	p[14] = static_cast<uint8_t>(static_cast<int8_t>(cfg.exposure));
	p[15] = static_cast<uint8_t>(cfg.zoom_x10);
	p[16] = static_cast<uint8_t>(cam_len);
	if (cam_len > 0)
		memcpy(p + 17, cfg.camera_id.data(), cam_len);
	return b;
}

// Cosas que el hilo de red le manda al móvil cuando toca:
//  - un keyframe nuevo si la decodificación se atrasó y se descartaron frames;
//  - los ajustes de OBS si han cambiado (o el móvil acaba de conectar).
static bool sync_control(phonecam_source *s, socket_t c)
{
	if (!s->control_ok)
		return true;

	if (s->worker && s->worker->take_keyframe_request()) {
		uint8_t b[pc::kHeaderSize];
		write_header(b, pc::kKeyframeReq, 0);
		if (!send_all(c, b, sizeof(b)))
			return false;
	}

	const uint32_t v = s->cfg_version.load();
	if (v == s->sent_version)
		return true;

	stream_settings cfg;
	{
		std::lock_guard<std::mutex> lock(s->cfg_mutex);
		cfg = s->cfg;
	}
	if (s->worker) {
		s->worker->set_backlog_ms(cfg.backlog_ms);
		s->worker->set_prefer_hw(cfg.hw_decode);
	}

	const std::vector<uint8_t> b = build_control(cfg);
	s->sent_version = v;
	blog(LOG_INFO,
	     LOG_PREFIX "sending settings to phone: %dx%d @ %d fps, %d kbps, codec %d, camera '%s', zoom %.1fx",
	     cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps, cfg.codec,
	     cfg.camera_id.empty() ? "auto" : cfg.camera_id.c_str(), cfg.zoom_x10 / 10.0);
	return send_all(c, b.data(), b.size());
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

static void store_cameras(phonecam_source *s, const std::vector<uint8_t> &payload)
{
	std::vector<std::pair<std::string, std::string>> list;
	const std::string txt(payload.begin(), payload.end());
	size_t pos = 0;
	while (pos < txt.size()) {
		size_t nl = txt.find('\n', pos);
		if (nl == std::string::npos)
			nl = txt.size();
		const std::string line = txt.substr(pos, nl - pos);
		pos = nl + 1;
		const size_t tab = line.find('\t');
		if (tab != std::string::npos && tab > 0 && tab + 1 < line.size())
			list.emplace_back(line.substr(0, tab), line.substr(tab + 1));
	}
	blog(LOG_INFO, LOG_PREFIX "phone reports %zu camera(s)", list.size());
	std::lock_guard<std::mutex> lock(s->cams_mutex);
	s->cams = std::move(list);
}

static void handle_client(phonecam_source *s, socket_t c)
{
	int one = 1;
	setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
	int rcvbuf = 1 << 20;
	setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&rcvbuf), sizeof(rcvbuf));

	stream_settings cfg0;
	{
		std::lock_guard<std::mutex> lock(s->cfg_mutex);
		cfg0 = s->cfg;
	}
	DecodeWorker worker([s](const AVFrame *fr) { output_frame(s, fr); }, cfg0.hw_decode, cfg0.backlog_ms);
	s->worker = &worker;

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
			blog(LOG_INFO, LOG_PREFIX "stream: codec=%d %dx%d @ %d fps", codec, w, hgt, fps);
			worker.set_config(codec, payload.data() + 8, payload.size() - 8);
			break;
		}
		case pc::kVideo:
			worker.push_video(payload.data(), payload.size(), (h.flags & pc::kFlagKeyframe) != 0);
			break;
		case pc::kCameras:
			store_cameras(s, payload);
			break;
		default: // kPing y tipos futuros: se ignoran
			break;
		}
	}
	s->worker = nullptr;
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
	const int kbps = static_cast<int>(obs_data_get_int(settings, "bitrate_kbps"));
	if (kbps >= 500 && kbps <= 200000)
		cfg.bitrate_kbps = kbps;

	// Avanzado
	cfg.camera_id = obs_data_get_string(settings, "camera");
	cfg.zoom_x10 = std::clamp(static_cast<int>(std::lround(obs_data_get_double(settings, "zoom") * 10.0)), 5, 100);
	cfg.stabilization = obs_data_get_bool(settings, "stabilization");
	cfg.exposure = std::clamp(static_cast<int>(obs_data_get_int(settings, "exposure")), -12, 12);
	cfg.keyint_s = std::clamp(static_cast<int>(obs_data_get_int(settings, "keyint")), 1, 10);
	cfg.vbr = obs_data_get_int(settings, "bitrate_mode") == 1;
	cfg.hw_decode = obs_data_get_bool(settings, "hw_decode");
	cfg.backlog_ms = std::clamp(static_cast<int>(obs_data_get_int(settings, "backlog_ms")), 20, 1000);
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
	obs_data_set_default_int(settings, "bitrate_kbps", 20000);

	obs_data_set_default_bool(settings, "show_advanced", false);
	obs_data_set_default_string(settings, "camera", "");
	obs_data_set_default_double(settings, "zoom", 1.0);
	obs_data_set_default_bool(settings, "stabilization", false);
	obs_data_set_default_int(settings, "exposure", 0);
	obs_data_set_default_int(settings, "keyint", 1);
	obs_data_set_default_int(settings, "bitrate_mode", 0);
	obs_data_set_default_int(settings, "backlog_ms", 100);
	obs_data_set_default_bool(settings, "hw_decode", true);
}

static const char *const kAdvancedKeys[] = {"camera",       "zoom",       "stabilization", "exposure",
					    "keyint",       "bitrate_mode", "backlog_ms",  "hw_decode"};

// Casilla "Mostrar ajustes avanzados": enseña u oculta el resto sin recargar el diálogo.
static bool on_advanced_toggled(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const bool show = obs_data_get_bool(settings, "show_advanced");
	for (const char *key : kAdvancedKeys) {
		obs_property_t *p = obs_properties_get(props, key);
		if (p)
			obs_property_set_visible(p, show);
	}
	return true;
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

	// --- Ajustes principales: se envían al móvil nada más cambiarlos ---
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

	// Igual que en los ajustes de salida de OBS: en kbps (60000 kbps = 60 Mbps).
	obs_properties_add_int(p, "bitrate_kbps", "Bitrate (kbps)", 1000, 200000, 500);

	// --- Avanzado ---
	bool show = false;
	std::string saved_camera;
	if (s && s->source) {
		obs_data_t *st = obs_source_get_settings(s->source);
		show = obs_data_get_bool(st, "show_advanced");
		saved_camera = obs_data_get_string(st, "camera");
		obs_data_release(st);
	}

	obs_property_t *adv = obs_properties_add_bool(p, "show_advanced", "Show advanced settings");
	obs_property_set_modified_callback(adv, on_advanced_toggled);

	obs_property_t *cam = obs_properties_add_list(p, "camera", "Phone camera (connect the phone first)",
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(cam, "Auto (main back camera)", "");
	bool saved_listed = saved_camera.empty();
	if (s) {
		std::lock_guard<std::mutex> lock(s->cams_mutex);
		for (const auto &c : s->cams) {
			obs_property_list_add_string(cam, c.second.c_str(), c.first.c_str());
			if (c.first == saved_camera)
				saved_listed = true;
		}
	}
	if (!saved_listed) {
		const std::string label = "Camera id " + saved_camera + " (saved; phone not connected)";
		obs_property_list_add_string(cam, label.c_str(), saved_camera.c_str());
	}

	obs_properties_add_float_slider(p, "zoom", "Zoom (x)  [0.5-0.6 = ultra-wide if the phone supports it]", 0.5, 10.0, 0.1);
	obs_properties_add_bool(p, "stabilization", "Stabilization (adds a little latency and crops the image)");
	obs_properties_add_int_slider(p, "exposure", "Exposure compensation (steps, usually 1/3 EV)", -12, 12, 1);
	obs_properties_add_int_slider(p, "keyint", "Keyframe interval (seconds)", 1, 10, 1);

	obs_property_t *mode = obs_properties_add_list(p, "bitrate_mode", "Bitrate mode", OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(mode, "CBR (constant, steadier over Wi-Fi)", 0);
	obs_property_list_add_int(mode, "VBR (variable, better quality, less steady)", 1);

	obs_properties_add_int_slider(p, "backlog_ms", "Max decoder backlog (ms): lower = less delay, more drops", 20,
				      500, 10);
	obs_properties_add_bool(p, "hw_decode", "Hardware decoding (GPU)");

	for (const char *key : kAdvancedKeys) {
		obs_property_t *prop = obs_properties_get(p, key);
		if (prop)
			obs_property_set_visible(prop, show);
	}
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
