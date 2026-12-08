// Hilo de decodificación con cola limitada.
//
// El hilo de red solo lee del socket y encola; este hilo decodifica. Así, si la decodificación se
// atrasa, la cola no crece sin límite ni se llena el buffer TCP (que era lo que disparaba la
// latencia a 1440p / 60 fps): al pasarse del límite se descarta lo atrasado y se pide al móvil un
// keyframe para retomar enseguida.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "video-decoder.h"

class DecodeWorker {
public:
	using FrameSink = std::function<void(const AVFrame *)>;

	DecodeWorker(FrameSink sink, bool prefer_hw, int backlog_ms);
	~DecodeWorker();
	DecodeWorker(const DecodeWorker &) = delete;
	DecodeWorker &operator=(const DecodeWorker &) = delete;

	// Llegó un CONFIG (o cambió): reabre el decodificador y espera un keyframe.
	void set_config(int codec, const uint8_t *extradata, size_t size);

	// Encola una unidad de acceso. Aplica la política de descarte si hay atraso.
	void push_video(const uint8_t *data, size_t size, bool keyframe);

	// Cambios en caliente desde las propiedades de OBS.
	void set_prefer_hw(bool hw);
	void set_backlog_ms(int ms) { backlog_ns_ = static_cast<int64_t>(ms) * 1000000; }

	// true (como mucho cada 300 ms) si hay que pedir un keyframe al móvil.
	bool take_keyframe_request();

private:
	struct Item {
		bool config = false;
		bool key = false;
		bool hw = false;
		int codec = 0;
		uint64_t t_ns = 0;
		std::vector<uint8_t> data;
	};

	void run();
	void enqueue_config_locked(int codec, const std::vector<uint8_t> &extra, bool hw);

	FrameSink sink_;
	std::mutex m_;
	std::condition_variable cv_;
	std::deque<Item> q_;
	bool stop_ = false;
	bool waiting_key_ = true;
	bool prefer_hw_;
	int last_codec_ = 0;
	std::vector<uint8_t> last_extra_;

	std::atomic<int64_t> backlog_ns_;
	std::atomic<bool> request_key_{false};
	std::atomic<uint64_t> dropped_{0};
	uint64_t last_request_ns_ = 0;

	std::thread thread_;
};
