#include "video-decoder.h"

#include <cstring>

#include "protocol.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}

VideoDecoder::~VideoDecoder()
{
	close();
}

bool VideoDecoder::open(int codec, const uint8_t *extradata, size_t extradata_size)
{
	close();

	const AVCodecID id = (codec == pc::kCodecHevc) ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
	const AVCodec *dec = avcodec_find_decoder(id);
	if (!dec)
		return false;

	ctx_ = avcodec_alloc_context3(dec);
	if (!ctx_)
		return false;

	// Latencia mínima: sin reordenar, sin frame-threading (que añade N frames de retardo).
	ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
	ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
	ctx_->thread_type = FF_THREAD_SLICE;
	ctx_->thread_count = 0;

	if (extradata_size > 0) {
		ctx_->extradata = static_cast<uint8_t *>(av_mallocz(extradata_size + AV_INPUT_BUFFER_PADDING_SIZE));
		if (!ctx_->extradata) {
			close();
			return false;
		}
		memcpy(ctx_->extradata, extradata, extradata_size);
		ctx_->extradata_size = static_cast<int>(extradata_size);
	}

	if (avcodec_open2(ctx_, dec, nullptr) < 0) {
		close();
		return false;
	}

	frame_ = av_frame_alloc();
	pkt_ = av_packet_alloc();
	if (!frame_ || !pkt_) {
		close();
		return false;
	}
	return true;
}

void VideoDecoder::close()
{
	if (pkt_)
		av_packet_free(&pkt_);
	if (frame_)
		av_frame_free(&frame_);
	if (ctx_)
		avcodec_free_context(&ctx_);
}

void VideoDecoder::decode(const uint8_t *data, size_t size, const FrameCallback &cb)
{
	if (!ctx_ || size == 0)
		return;

	if (av_new_packet(pkt_, static_cast<int>(size)) < 0)
		return;
	memcpy(pkt_->data, data, size);

	const int ret = avcodec_send_packet(ctx_, pkt_);
	av_packet_unref(pkt_);
	if (ret < 0)
		return; // paquete corrupto: seguimos, el siguiente keyframe lo recupera

	while (avcodec_receive_frame(ctx_, frame_) >= 0) {
		cb(frame_);
		av_frame_unref(frame_);
	}
}
