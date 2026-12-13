/*
Multi Source Record for OBS Studio
Copyright (C) 2026 Travvvman

Read-only level meter. Connects to an audio_t mix (the same audio_t + mixer
index an MSR stream audio encoder reads) and tracks peak levels, so the dock
shows what the stream encoder is actually being fed. Never modifies audio.
*/
#pragma once

#include <obs.h>
#include <media-io/audio-io.h>
#include <atomic>
#include <mutex>
#include <cstdint>

class MsrAudioMeter {
public:
	MsrAudioMeter() = default;
	~MsrAudioMeter();

	MsrAudioMeter(const MsrAudioMeter &) = delete;
	MsrAudioMeter &operator=(const MsrAudioMeter &) = delete;

	/** Attach to audio/mix. No-op if already attached to the same pair. */
	void attach(audio_t *audio, size_t mix_idx);
	/** Detach. When disconnect is false the audio_t may already be closed, so it is only forgotten. */
	void detach(bool disconnect = true);
	bool attached() const;
	audio_t *audio() const;
	size_t mix_idx() const;

	struct Levels {
		bool attached = false;
		bool receiving = false; /* callbacks arrived recently */
		float peak_db[2] = {-100.0f, -100.0f};
	};
	/** Peak (dBFS) since the previous call; also reports whether samples are arriving. */
	Levels read();

private:
	static void callback(void *param, size_t mix_idx, struct audio_data *data);

	mutable std::mutex mutex_;
	audio_t *audio_ = nullptr;
	size_t mix_idx_ = 0;
	std::atomic<float> peak_[2]{{0.0f}, {0.0f}};
	std::atomic<uint64_t> last_cb_ns_{0};
};
