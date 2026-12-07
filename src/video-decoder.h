// Decodificador H.264/HEVC de baja latencia sobre el FFmpeg que ya incluye OBS.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;

class VideoDecoder {
public:
	using FrameCallback = std::function<void(const AVFrame *)>;

	VideoDecoder() = default;
	~VideoDecoder();
	VideoDecoder(const VideoDecoder &) = delete;
	VideoDecoder &operator=(const VideoDecoder &) = delete;

	// codec: pc::kCodecH264 / pc::kCodecHevc. extradata: SPS/PPS(/VPS) en Annex-B.
	bool open(int codec, const uint8_t *extradata, size_t extradata_size);
	void close();
	bool is_open() const { return ctx_ != nullptr; }

	// Decodifica una unidad de acceso completa (Annex-B); llama a cb por cada imagen resultante.
	void decode(const uint8_t *data, size_t size, const FrameCallback &cb);

private:
	AVCodecContext *ctx_ = nullptr;
	AVFrame *frame_ = nullptr;
	AVPacket *pkt_ = nullptr;
};
