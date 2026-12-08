#include "video-decoder.h"

#include <cstring>

#include "protocol.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
}

// Con D3D11VA el decodificador nos ofrece varios formatos: preferimos el de GPU y, si no está
// (resolución o perfil no soportados), el primero que no sea de aceleración (software).
static enum AVPixelFormat choose_format(AVCodecContext *, const enum AVPixelFormat *fmts)
{
	for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
		if (*p == AV_PIX_FMT_D3D11)
			return *p;
	}
	for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
		const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(*p);
		if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL))
			return *p;
	}
	return AV_PIX_FMT_NONE;
}

VideoDecoder::~VideoDecoder()
{
	close();
}

bool VideoDecoder::open(int codec, const uint8_t *extradata, size_t extradata_size, bool prefer_hw)
{
	if (prefer_hw && open_impl(codec, extradata, extradata_size, true))
		return true;
	return open_impl(codec, extradata, extradata_size, false);
}

bool VideoDecoder::open_impl(int codec, const uint8_t *extradata, size_t extradata_size, bool hw)
{
	close();

	const AVCodecID id = (codec == pc::kCodecHevc) ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
	const AVCodec *dec = avcodec_find_decoder(id);
	if (!dec)
		return false;

	ctx_ = avcodec_alloc_context3(dec);
	if (!ctx_)
		return false;

	// Latencia mínima: sin reordenar y sin frame-threading (que añade N frames de retardo).
	ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
	ctx_->flags2 |= AV_CODEC_FLAG2_FAST;

	if (hw) {
		if (av_hwdevice_ctx_create(&hw_device_, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) < 0) {
			close();
			return false;
		}
		ctx_->hw_device_ctx = av_buffer_ref(hw_device_);
		ctx_->get_format = choose_format;
		ctx_->thread_count = 1;
	} else {
		ctx_->thread_type = FF_THREAD_SLICE;
		ctx_->thread_count = 0;
	}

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
	sw_frame_ = av_frame_alloc();
	pkt_ = av_packet_alloc();
	if (!frame_ || !sw_frame_ || !pkt_) {
		close();
		return false;
	}
	hw_requested_ = hw;
	return true;
}

void VideoDecoder::close()
{
	if (pkt_)
		av_packet_free(&pkt_);
	if (sw_frame_)
		av_frame_free(&sw_frame_);
	if (frame_)
		av_frame_free(&frame_);
	if (ctx_)
		avcodec_free_context(&ctx_);
	if (hw_device_)
		av_buffer_unref(&hw_device_);
	hw_requested_ = false;
	hw_active_ = false;
	got_frame_ = false;
	hw_errors_ = 0;
}

const char *VideoDecoder::backend() const
{
	if (!ctx_)
		return "closed";
	if (hw_active_)
		return "D3D11VA (GPU)";
	if (hw_requested_ && !got_frame_)
		return "starting (GPU requested)";
	return "software (CPU)";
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
		got_frame_ = true;
		const AVFrame *out = frame_;

		if (frame_->format == AV_PIX_FMT_D3D11) {
			// Frame en la GPU: lo traemos a memoria de sistema (NV12) para dárselo a OBS.
			hw_active_ = true;
			av_frame_unref(sw_frame_);
			if (av_hwframe_transfer_data(sw_frame_, frame_, 0) < 0) {
				hw_errors_++;
				av_frame_unref(frame_);
				continue;
			}
			hw_errors_ = 0;
			av_frame_copy_props(sw_frame_, frame_);
			out = sw_frame_;
		}

		cb(out);
		av_frame_unref(sw_frame_);
		av_frame_unref(frame_);
	}
}
