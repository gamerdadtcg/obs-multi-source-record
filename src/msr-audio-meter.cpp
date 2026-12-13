/*
Multi Source Record for OBS Studio
Copyright (C) 2026 Travvvman
*/
#include "msr-audio-meter.hpp"
#include "plugin-support.h"

#include <util/platform.h>
#include <cmath>

MsrAudioMeter::~MsrAudioMeter()
{
	detach(true);
}

void MsrAudioMeter::attach(audio_t *audio, size_t mix_idx)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (audio_ == audio && mix_idx_ == mix_idx && audio)
		return;
	if (audio_) {
		audio_output_disconnect(audio_, mix_idx_, callback, this);
		audio_ = nullptr;
	}
	peak_[0].store(0.0f);
	peak_[1].store(0.0f);
	last_cb_ns_.store(0);
	if (!audio)
		return;
	struct audio_convert_info conv = {};
	conv.samples_per_sec = audio_output_get_sample_rate(audio);
	conv.format = AUDIO_FORMAT_FLOAT_PLANAR;
	conv.speakers = SPEAKERS_STEREO;
	if (audio_output_connect(audio, mix_idx_ = mix_idx, &conv, callback, this)) {
		audio_ = audio;
		obs_log(LOG_INFO, "vertical audio meter attached (mix %zu)", mix_idx + 1);
	}
}

void MsrAudioMeter::detach(bool disconnect)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (audio_ && disconnect)
		audio_output_disconnect(audio_, mix_idx_, callback, this);
	audio_ = nullptr;
}

bool MsrAudioMeter::attached() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return audio_ != nullptr;
}

audio_t *MsrAudioMeter::audio() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return audio_;
}

size_t MsrAudioMeter::mix_idx() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return mix_idx_;
}

void MsrAudioMeter::callback(void *param, size_t, struct audio_data *data)
{
	auto *self = static_cast<MsrAudioMeter *>(param);
	if (!self || !data || !data->frames)
		return;
	for (size_t ch = 0; ch < 2; ch++) {
		const float *in = (const float *)data->data[ch];
		if (!in)
			continue;
		float pk = 0.0f;
		for (uint32_t i = 0; i < data->frames; i++) {
			const float a = std::fabs(in[i]);
			if (a > pk)
				pk = a;
		}
		float cur = self->peak_[ch].load(std::memory_order_relaxed);
		while (pk > cur && !self->peak_[ch].compare_exchange_weak(cur, pk, std::memory_order_relaxed)) {
		}
	}
	self->last_cb_ns_.store(os_gettime_ns(), std::memory_order_relaxed);
}

MsrAudioMeter::Levels MsrAudioMeter::read()
{
	Levels l;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		l.attached = audio_ != nullptr;
	}
	if (!l.attached)
		return l;
	const uint64_t last = last_cb_ns_.load(std::memory_order_relaxed);
	l.receiving = last != 0 && os_gettime_ns() - last < 500000000ULL;
	for (int ch = 0; ch < 2; ch++) {
		const float pk = peak_[ch].exchange(0.0f, std::memory_order_relaxed);
		l.peak_db[ch] = pk > 0.00001f ? 20.0f * std::log10(pk) : -100.0f;
	}
	return l;
}
