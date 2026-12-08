#include "decode-worker.h"

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <utility>

#define LOG_PREFIX "[phonecam] "

DecodeWorker::DecodeWorker(FrameSink sink, bool prefer_hw, int backlog_ms)
	: sink_(std::move(sink)),
	  prefer_hw_(prefer_hw),
	  backlog_ns_(static_cast<int64_t>(backlog_ms) * 1000000)
{
	thread_ = std::thread([this] { run(); });
}

DecodeWorker::~DecodeWorker()
{
	{
		std::lock_guard<std::mutex> lk(m_);
		stop_ = true;
	}
	cv_.notify_all();
	if (thread_.joinable())
		thread_.join();
}

void DecodeWorker::enqueue_config_locked(int codec, const std::vector<uint8_t> &extra, bool hw)
{
	Item it;
	it.config = true;
	it.codec = codec;
	it.hw = hw;
	it.data = extra;
	q_.push_back(std::move(it));
	waiting_key_ = true; // tras (re)abrir el decodificador solo sirve empezar en un keyframe
	cv_.notify_one();
}

void DecodeWorker::set_config(int codec, const uint8_t *extradata, size_t size)
{
	std::lock_guard<std::mutex> lk(m_);
	last_codec_ = codec;
	last_extra_.assign(extradata, extradata + size);
	enqueue_config_locked(codec, last_extra_, prefer_hw_);
}

void DecodeWorker::set_prefer_hw(bool hw)
{
	std::lock_guard<std::mutex> lk(m_);
	if (hw == prefer_hw_)
		return;
	prefer_hw_ = hw;
	if (last_codec_ != 0) {
		enqueue_config_locked(last_codec_, last_extra_, hw);
		request_key_ = true;
	}
}

bool DecodeWorker::take_keyframe_request()
{
	if (!request_key_.exchange(false))
		return false;
	const uint64_t now = os_gettime_ns();
	if (now - last_request_ns_ < 300ull * 1000000ull)
		return false;
	last_request_ns_ = now;
	return true;
}

void DecodeWorker::push_video(const uint8_t *data, size_t size, bool keyframe)
{
	const uint64_t now = os_gettime_ns();
	std::lock_guard<std::mutex> lk(m_);

	if (waiting_key_) {
		if (!keyframe) {
			dropped_++;
			return;
		}
		waiting_key_ = false;
	}

	// Atraso = cuánto lleva esperando el vídeo más antiguo de la cola.
	const uint64_t limit = static_cast<uint64_t>(std::max<int64_t>(backlog_ns_.load(), 1000000));
	const Item *oldest = nullptr;
	for (const Item &it : q_) {
		if (!it.config) {
			oldest = &it;
			break;
		}
	}
	if (oldest && now - oldest->t_ns > limit) {
		size_t removed = 0;
		for (auto it = q_.begin(); it != q_.end();) {
			if (!it->config) {
				it = q_.erase(it);
				removed++;
			} else {
				++it;
			}
		}
		dropped_ += removed;
		if (!keyframe) {
			// Sin referencia válida: esperamos al keyframe y se lo pedimos al móvil.
			waiting_key_ = true;
			request_key_ = true;
			dropped_++;
			return;
		}
	}

	Item it;
	it.key = keyframe;
	it.t_ns = now;
	it.data.assign(data, data + size);
	q_.push_back(std::move(it));
	cv_.notify_one();
}

void DecodeWorker::run()
{
	VideoDecoder dec;
	int cur_codec = 0;
	std::vector<uint8_t> cur_extra;

	// Estadísticas (se imprimen cada 5 s para poder diagnosticar la latencia desde el registro de OBS).
	uint64_t win_start = os_gettime_ns();
	uint64_t frames = 0;
	double dec_sum_ms = 0.0, dec_max_ms = 0.0, wait_max_ms = 0.0;
	uint64_t dropped_prev = 0;

	for (;;) {
		Item it;
		{
			std::unique_lock<std::mutex> lk(m_);
			cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
			if (stop_)
				return;
			it = std::move(q_.front());
			q_.pop_front();

			// Si este frame ya espera más de lo tolerado, decodificarlo solo mostraría imagen vieja:
			// se tira todo el vídeo pendiente y se pide un keyframe al móvil para retomar al día.
			// (Pasa cuando el decodificador no da abasto, o tras una ráfaga de red.)
			if (!it.config) {
				const uint64_t limit = static_cast<uint64_t>(std::max<int64_t>(backlog_ns_.load(), 1000000));
				if (os_gettime_ns() - it.t_ns > limit) {
					size_t removed = 1;
					for (auto q = q_.begin(); q != q_.end();) {
						if (!q->config) {
							q = q_.erase(q);
							removed++;
						} else {
							++q;
						}
					}
					dropped_ += removed;
					waiting_key_ = true;
					request_key_ = true;
					continue;
				}
			}
		}

		if (it.config) {
			cur_codec = it.codec;
			cur_extra = it.data;
			if (dec.open(it.codec, it.data.data(), it.data.size(), it.hw))
				blog(LOG_INFO, LOG_PREFIX "decoder ready (requested %s)", it.hw ? "GPU" : "CPU");
			else
				blog(LOG_ERROR, LOG_PREFIX "cannot open decoder (codec %d)", it.codec);
			continue;
		}
		if (!dec.is_open())
			continue;

		const uint64_t t0 = os_gettime_ns();
		wait_max_ms = std::max(wait_max_ms, double(t0 - it.t_ns) / 1e6);
		dec.decode(it.data.data(), it.data.size(), [&](const AVFrame *fr) {
			sink_(fr);
			frames++;
		});
		const double ms = double(os_gettime_ns() - t0) / 1e6;
		dec_sum_ms += ms;
		dec_max_ms = std::max(dec_max_ms, ms);

		if (dec.hw_failed()) {
			blog(LOG_WARNING, LOG_PREFIX "GPU decoding keeps failing, switching to CPU");
			dec.open(cur_codec, cur_extra.data(), cur_extra.size(), false);
			{
				std::lock_guard<std::mutex> lk(m_);
				prefer_hw_ = false;
				waiting_key_ = true;
			}
			request_key_ = true;
		}

		const uint64_t now = os_gettime_ns();
		if (now - win_start >= 5000000000ull) {
			const double secs = double(now - win_start) / 1e9;
			const uint64_t dropped = dropped_.load();
			if (frames > 0 || dropped != dropped_prev) {
				blog(LOG_INFO,
				     LOG_PREFIX "%.1f fps | decode avg %.1f ms, max %.1f ms | waited in queue max %.0f ms | "
						"dropped %llu | %s",
				     static_cast<double>(frames) / secs, frames ? dec_sum_ms / static_cast<double>(frames) : 0.0,
			     dec_max_ms, wait_max_ms,
				     static_cast<unsigned long long>(dropped - dropped_prev), dec.backend());
			}
			dropped_prev = dropped;
			win_start = now;
			frames = 0;
			dec_sum_ms = dec_max_ms = wait_max_ms = 0.0;
		}
	}
}
