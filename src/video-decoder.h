// Decodificador H.264/HEVC de baja latencia sobre el FFmpeg que se enlaza con el plugin.
// Intenta decodificar en la GPU (D3D11VA); si no puede, cae a software sin que el usuario haga nada.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

class VideoDecoder {
public:
	// El AVFrame entregado siempre está en memoria de sistema (YUV420P o NV12).
	using FrameCallback = std::function<void(const AVFrame *)>;

	VideoDecoder() = default;
	~VideoDecoder();
	VideoDecoder(const VideoDecoder &) = delete;
	VideoDecoder &operator=(const VideoDecoder &) = delete;

	// codec: pc::kCodecH264 / pc::kCodecHevc. extradata: SPS/PPS(/VPS) en Annex-B.
	// prefer_hw: probar D3D11VA primero (si falla, abre en software).
	bool open(int codec, const uint8_t *extradata, size_t extradata_size, bool prefer_hw);
	void close();
	bool is_open() const { return ctx_ != nullptr; }

	// Decodifica una unidad de acceso completa (Annex-B); llama a cb por cada imagen resultante.
	void decode(const uint8_t *data, size_t size, const FrameCallback &cb);

	// "D3D11VA", "software" o "starting (hw)" hasta que salga el primer frame.
	const char *backend() const;

	// true si la GPU falla repetidamente al devolver frames: conviene reabrir en software.
	bool hw_failed() const { return hw_errors_ >= 3; }

private:
	bool open_impl(int codec, const uint8_t *extradata, size_t extradata_size, bool hw);

	AVCodecContext *ctx_ = nullptr;
	AVFrame *frame_ = nullptr;
	AVFrame *sw_frame_ = nullptr;
	AVPacket *pkt_ = nullptr;
	AVBufferRef *hw_device_ = nullptr;
	bool hw_requested_ = false;
	bool hw_active_ = false;
	bool got_frame_ = false;
	int hw_errors_ = 0;
};
