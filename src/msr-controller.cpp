/*
Multi Source Record for OBS Studio
Copyright (C) 2026 Travvvman

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "msr-controller.hpp"
#include "msr-private-audio.hpp"

#include <cstdint>
#include "msr-stream-session.hpp"
#include "msr-vertical-canvas.hpp"
#include "msr-vertical-audio.hpp"
#include "plugin-support.h"
#include "obs-websocket-api.h"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>
#include <util/config-file.h>
#include <graphics/matrix4.h>
#include <graphics/vec3.h>

#include <fstream>
#include <sstream>
#include <string>
#include <cstring>

MsrController *MsrController::instance_ = nullptr;

MsrController *MsrController::instance()
{
	return instance_;
}

void MsrController::create()
{
	if (!instance_)
		instance_ = new MsrController();
}

void MsrController::destroy()
{
	delete instance_;
	instance_ = nullptr;
}

MsrController::~MsrController()
{
	vertical_meter_stop();
	MsrSourceRecordAudio::instance().stop();
	unregister_hotkey();
	stop_streams();
	stop_replays();
	stop_all();
}

void MsrController::vertical_meter_stop()
{
	/* Private vertical mix audio_t may already be closed; only disconnect from OBS main audio. */
	vertical_meter_.detach(!vertical_meter_uses_mix_);
}

MsrController::VerticalMeterInfo MsrController::vertical_meter_poll()
{
	VerticalMeterInfo info;
	MsrSettings s = settings();
	const std::vector<std::string> active = active_stream_names();
	const MsrStreamDestination *pick = nullptr;
	for (const auto &d : s.destinations) {
		if (d.orientation != MsrOrientation::Vertical)
			continue;
		bool is_active = false;
		for (const auto &n : active)
			if (n == d.name)
				is_active = true;
		if (is_active) {
			pick = &d;
			info.streaming = true;
			break;
		}
		if (!pick || (d.enabled && !pick->enabled))
			pick = &d;
	}
	if (!pick) {
		vertical_meter_stop();
		return info;
	}
	info.has_destination = true;
	info.dest_name = pick->name;

	audio_t *target = nullptr;
	size_t mix = 0;
	bool uses_mix = false;
	if (pick->vertical_audio_mode == MsrVerticalAudioMode::VerticalMix) {
		auto *vc = MsrVerticalCanvas::instance();
		target = vc ? vc->audio() : nullptr;
		uses_mix = true;
		info.label = "MSR vertical mix";
	} else {
		target = obs_get_audio();
		const uint32_t mask = pick->audio_track_mask ? pick->audio_track_mask : 1u;
		for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
			if (mask & (1u << i)) {
				mix = i;
				break;
			}
		}
		info.label = "OBS track " + std::to_string(mix + 1);
	}
	if (vertical_meter_.attached() &&
	    (vertical_meter_.audio() != target || vertical_meter_.mix_idx() != mix))
		vertical_meter_.detach(!vertical_meter_uses_mix_);
	vertical_meter_uses_mix_ = uses_mix;
	vertical_meter_.attach(target, mix);
	auto lv = vertical_meter_.read();
	info.receiving = lv.receiving;
	info.peak_db[0] = lv.peak_db[0];
	info.peak_db[1] = lv.peak_db[1];
	return info;
}

std::string MsrController::settings_path() const
{
	char *base = obs_module_config_path(nullptr);
	if (base) {
		os_mkdirs(base);
		bfree(base);
	}

	char *profile = obs_frontend_get_current_profile();
	std::string name = "settings";
	if (profile && *profile) {
		name += "-";
		for (const char *p = profile; *p; ++p) {
			char c = *p;
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
			    c == '_')
				name.push_back(c);
			else
				name.push_back('_');
		}
	}
	bfree(profile);
	name += ".json";

	char *path = obs_module_config_path(name.c_str());
	std::string out = path ? path : name;
	bfree(path);
	return out;
}

void MsrController::load_settings()
{
	std::lock_guard<std::mutex> lock(mutex_);
	settings_ = MsrSettings{};

	/* Prefer last OBS recording path as default folder. */
	config_t *profile_cfg = obs_frontend_get_profile_config();
	if (profile_cfg) {
		const char *mode = config_get_string(profile_cfg, "Output", "Mode");
		bool adv = mode && (strcmp(mode, "Advanced") == 0 || strcmp(mode, "advanced") == 0);
		const char *path = nullptr;
		if (adv)
			path = config_get_string(profile_cfg, "AdvOut", "RecFilePath");
		if (!path || !*path)
			path = config_get_string(profile_cfg, "SimpleOutput", "FilePath");
		if (path && *path)
			settings_.output_folder = path;
	}

	std::ifstream in(settings_path());
	if (!in)
		return;

	std::stringstream buf;
	buf << in.rdbuf();
	std::string json = buf.str();
	/* Strip UTF-8 BOM (common when settings are written from PowerShell). */
	if (json.size() >= 3 && (unsigned char)json[0] == 0xEF && (unsigned char)json[1] == 0xBB &&
	    (unsigned char)json[2] == 0xBF)
		json.erase(0, 3);
	obs_data_t *data = obs_data_create_from_json(json.c_str());
	if (!data) {
		obs_log(LOG_WARNING, "failed to parse settings JSON at %s", settings_path().c_str());
		return;
	}

	const char *folder = obs_data_get_string(data, "output_folder");
	if (folder && *folder)
		settings_.output_folder = folder;
	const char *pattern = obs_data_get_string(data, "filename_pattern");
	if (pattern && *pattern)
		settings_.filename_pattern = pattern;
	/* Migrate known legacy MSR filename patterns to date + 12h AM/PM. */
	if (settings_.filename_pattern == "{source}_{orientation}_{date}_{time}" ||
	    settings_.filename_pattern == "{source}_{orientation}_{time}")
		settings_.filename_pattern = "{source} {date} {time}";
	const char *container = obs_data_get_string(data, "container");
	if (container && *container)
		settings_.container = container;
	const char *encoder = obs_data_get_string(data, "video_encoder");
	if (encoder && *encoder)
		settings_.video_encoder = encoder;
	if (obs_data_has_user_value(data, "video_bitrate_kbps"))
		settings_.video_bitrate_kbps = (int)obs_data_get_int(data, "video_bitrate_kbps");
	if (obs_data_has_user_value(data, "audio_bitrate_kbps"))
		settings_.audio_bitrate_kbps = (int)obs_data_get_int(data, "audio_bitrate_kbps");
	if (obs_data_has_user_value(data, "vertical_width"))
		settings_.vertical_width = (int)obs_data_get_int(data, "vertical_width");
	if (obs_data_has_user_value(data, "vertical_height"))
		settings_.vertical_height = (int)obs_data_get_int(data, "vertical_height");
	if (obs_data_has_user_value(data, "vertical_transition_ms"))
		settings_.vertical_transition_ms = (int)obs_data_get_int(data, "vertical_transition_ms");
	settings_.auto_start = parse_auto_start_token(obs_data_get_string(data, "auto_start"),
						      (int)obs_data_get_int(data, "auto_start_code"));
	if (obs_data_has_user_value(data, "replay_enabled"))
		settings_.replay_enabled = obs_data_get_bool(data, "replay_enabled");
	if (obs_data_has_user_value(data, "replay_seconds"))
		settings_.replay_seconds = (int)obs_data_get_int(data, "replay_seconds");
	if (settings_.replay_seconds < 5)
		settings_.replay_seconds = 5;
	if (settings_.replay_seconds > 300)
		settings_.replay_seconds = 300;
	settings_.split_mode = parse_split_mode_token(obs_data_get_string(data, "split_mode"),
						      (int)obs_data_get_int(data, "split_mode_code"));
	if (obs_data_has_user_value(data, "split_time_min"))
		settings_.split_time_min = (int)obs_data_get_int(data, "split_time_min");
	if (obs_data_has_user_value(data, "split_size_mb"))
		settings_.split_size_mb = (int)obs_data_get_int(data, "split_size_mb");

	if (obs_data_has_user_value(data, "source_record_filter")) {
		const char *fn = obs_data_get_string(data, "source_record_filter");
		if (fn && *fn)
			settings_.source_record_filter = fn;
	}
	settings_.source_record_sources.clear();
	obs_data_array_t *sr_arr = obs_data_get_array(data, "source_record_sources");
	if (sr_arr) {
		const size_t n = obs_data_array_count(sr_arr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(sr_arr, i);
			const char *name = nullptr;
			if (obs_data_has_user_value(item, "source_name"))
				name = obs_data_get_string(item, "source_name");
			else
				name = obs_data_get_string(item, "name");
			/* Also allow plain string array entries via obs_data_get_string on item root — skip. */
			if ((!name || !*name) && obs_data_has_user_value(item, "value"))
				name = obs_data_get_string(item, "value");
			if (name && *name)
				settings_.source_record_sources.emplace_back(name);
			obs_data_release(item);
		}
		obs_data_array_release(sr_arr);
	}

	settings_.source_record_audio.clear();
	obs_data_array_t *sr_audio_arr = obs_data_get_array(data, "source_record_audio");
	if (sr_audio_arr) {
		const size_t n = obs_data_array_count(sr_audio_arr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(sr_audio_arr, i);
			MsrSettings::SourceRecordAudio row;
			row.source_name = obs_data_get_string(item, "source_name");
			row.audio_source = obs_data_get_string(item, "audio_source");
			if (!row.source_name.empty())
				settings_.source_record_audio.push_back(row);
			obs_data_release(item);
		}
		obs_data_array_release(sr_audio_arr);
	}

	obs_data_array_t *arr = obs_data_get_array(data, "sources");
	if (arr) {
		const size_t n = obs_data_array_count(arr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(arr, i);
			MsrSourceConfig cfg;
			cfg.source_name = obs_data_get_string(item, "source_name");
			cfg.enabled = obs_data_get_bool(item, "enabled");
			if (obs_data_has_user_value(item, "replay_enabled"))
				cfg.replay_enabled = obs_data_get_bool(item, "replay_enabled");
			cfg.orientation = parse_orientation_token(obs_data_get_string(item, "orientation"),
								  (int)obs_data_get_int(item, "orientation"));
			cfg.extra_audio_source = obs_data_get_string(item, "extra_audio_source");
			if (cfg.extra_audio_source == cfg.source_name)
				cfg.extra_audio_source.clear();
			if (!cfg.source_name.empty())
				settings_.sources.push_back(cfg);
			obs_data_release(item);
		}
		obs_data_array_release(arr);
	}

	obs_data_array_t *darr = obs_data_get_array(data, "destinations");
	if (darr) {
		const size_t n = obs_data_array_count(darr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(darr, i);
			MsrStreamDestination d;
			d.name = obs_data_get_string(item, "name");
			d.enabled = obs_data_get_bool(item, "enabled");
			d.orientation = parse_orientation_token(obs_data_get_string(item, "orientation"),
								(int)obs_data_get_int(item, "orientation"));
			if (d.orientation == MsrOrientation::Both)
				d.orientation = MsrOrientation::Horizontal;
			d.server_url = obs_data_get_string(item, "server_url");
			d.stream_key = obs_data_get_string(item, "stream_key");
			if (obs_data_has_user_value(item, "video_bitrate_kbps"))
				d.video_bitrate_kbps = (int)obs_data_get_int(item, "video_bitrate_kbps");
			if (obs_data_has_user_value(item, "audio_bitrate_kbps"))
				d.audio_bitrate_kbps = (int)obs_data_get_int(item, "audio_bitrate_kbps");
			if (obs_data_has_user_value(item, "audio_track_mask"))
				d.audio_track_mask = (uint32_t)obs_data_get_int(item, "audio_track_mask");
			if (d.audio_track_mask == 0)
				d.audio_track_mask = 1u;
			d.vertical_audio_mode = parse_vertical_audio_mode(obs_data_get_string(item, "vertical_audio_mode"));
			if (!d.name.empty())
				settings_.destinations.push_back(d);
			obs_data_release(item);
		}
		obs_data_array_release(darr);
	}
	/* Migrate: old global replay_enabled with no per-source flags → enable replay on recording sources. */
	bool any_source_replay = false;
	for (const auto &cfg : settings_.sources) {
		if (cfg.replay_enabled) {
			any_source_replay = true;
			break;
		}
	}
	if (settings_.replay_enabled && !any_source_replay) {
		for (auto &cfg : settings_.sources) {
			if (cfg.enabled)
				cfg.replay_enabled = true;
		}
	}
	settings_.replay_enabled = false;
	for (const auto &cfg : settings_.sources) {
		if (cfg.replay_enabled) {
			settings_.replay_enabled = true;
			break;
		}
	}
	obs_data_release(data);
}

void MsrController::save_settings()
{
	std::lock_guard<std::mutex> lock(mutex_);
	obs_data_t *data = obs_data_create();
	obs_data_set_string(data, "output_folder", settings_.output_folder.c_str());
	obs_data_set_string(data, "filename_pattern", settings_.filename_pattern.c_str());
	obs_data_set_string(data, "container", settings_.container.c_str());
	obs_data_set_string(data, "video_encoder", settings_.video_encoder.c_str());
	obs_data_set_int(data, "video_bitrate_kbps", settings_.video_bitrate_kbps);
	obs_data_set_int(data, "audio_bitrate_kbps", settings_.audio_bitrate_kbps);
	obs_data_set_int(data, "vertical_width", settings_.vertical_width);
	obs_data_set_int(data, "vertical_height", settings_.vertical_height);
	obs_data_set_int(data, "vertical_transition_ms", settings_.vertical_transition_ms);
	settings_.replay_enabled = false;
	for (const auto &cfg : settings_.sources) {
		if (cfg.replay_enabled) {
			settings_.replay_enabled = true;
			break;
		}
	}
	obs_data_set_string(data, "auto_start", auto_start_token(settings_.auto_start));
	obs_data_set_int(data, "auto_start_code", (int)settings_.auto_start);
	obs_data_set_bool(data, "replay_enabled", settings_.replay_enabled);
	obs_data_set_int(data, "replay_seconds", settings_.replay_seconds);
	obs_data_set_string(data, "split_mode", split_mode_token(settings_.split_mode));
	obs_data_set_int(data, "split_mode_code", (int)settings_.split_mode);
	obs_data_set_int(data, "split_time_min", settings_.split_time_min);
	obs_data_set_int(data, "split_size_mb", settings_.split_size_mb);

	obs_data_array_t *arr = obs_data_array_create();
	for (const auto &cfg : settings_.sources) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "source_name", cfg.source_name.c_str());
		obs_data_set_bool(item, "enabled", cfg.enabled);
		obs_data_set_bool(item, "replay_enabled", cfg.replay_enabled);
		obs_data_set_int(item, "orientation", static_cast<int>(cfg.orientation));
		obs_data_set_string(item, "extra_audio_source", cfg.extra_audio_source.c_str());
		obs_data_array_push_back(arr, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "sources", arr);
	obs_data_array_release(arr);

	obs_data_array_t *darr = obs_data_array_create();
	for (const auto &d : settings_.destinations) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", d.name.c_str());
		obs_data_set_bool(item, "enabled", d.enabled);
		obs_data_set_int(item, "orientation", static_cast<int>(d.orientation));
		obs_data_set_string(item, "orientation_name", orientation_token(d.orientation));
		obs_data_set_string(item, "server_url", d.server_url.c_str());
		obs_data_set_string(item, "stream_key", d.stream_key.c_str());
		obs_data_set_int(item, "video_bitrate_kbps", d.video_bitrate_kbps);
		obs_data_set_int(item, "audio_bitrate_kbps", d.audio_bitrate_kbps);
		obs_data_set_int(item, "audio_track_mask", (long long)d.audio_track_mask);
		obs_data_set_string(item, "vertical_audio_mode", vertical_audio_mode_token(d.vertical_audio_mode));
		obs_data_array_push_back(darr, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "destinations", darr);
	obs_data_array_release(darr);

	obs_data_set_string(data, "source_record_filter", settings_.source_record_filter.c_str());
	obs_data_array_t *sr_out = obs_data_array_create();
	for (const auto &name : settings_.source_record_sources) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "source_name", name.c_str());
		obs_data_array_push_back(sr_out, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "source_record_sources", sr_out);
	obs_data_array_release(sr_out);

	obs_data_array_t *sr_audio_out = obs_data_array_create();
	for (const auto &row : settings_.source_record_audio) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "source_name", row.source_name.c_str());
		obs_data_set_string(item, "audio_source", row.audio_source.c_str());
		obs_data_array_push_back(sr_audio_out, item);
		obs_data_release(item);
	}
	obs_data_set_array(data, "source_record_audio", sr_audio_out);
	obs_data_array_release(sr_audio_out);

	const char *json = obs_data_get_json(data);
	std::ofstream out(settings_path(), std::ios::trunc);
	if (out && json)
		out << json;
	obs_data_release(data);
}

MsrSettings MsrController::settings() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return settings_;
}

void MsrController::set_settings(const MsrSettings &s)
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		settings_ = s;
	}
	save_settings();
	sync_replays_to_settings();
}

bool MsrController::recording() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &s : sessions_) {
		if (s && s->active())
			return true;
	}
	return false;
}

std::vector<std::string> MsrController::active_outputs() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	std::vector<std::string> out;
	for (const auto &s : sessions_) {
		if (s && s->active())
			out.push_back(s->output_path());
	}
	return out;
}

void MsrController::set_state_callback(StateCallback cb)
{
	std::lock_guard<std::mutex> lock(mutex_);
	state_cb_ = std::move(cb);
}

void MsrController::notify_state()
{
	StateCallback cb;
	bool rec;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		cb = state_cb_;
		rec = false;
		for (const auto &s : sessions_) {
			if (s && s->active()) {
				rec = true;
				break;
			}
		}
	}
	if (cb)
		cb(rec);
}

bool MsrController::start_all()
{
	stop_all();

	MsrSettings snap;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		snap = settings_;
	}

	if (snap.output_folder.empty()) {
		obs_log(LOG_ERROR, "output folder is empty");
		return false;
	}

	bool any = false;
	bool want_vertical = false;
	std::vector<std::unique_ptr<MsrSession>> started;
	for (const auto &cfg : snap.sources) {
		if (!cfg.enabled || cfg.source_name.empty())
			continue;

		auto launch = [&](MsrOrientation ori) {
			auto session = std::make_unique<MsrSession>(cfg.source_name, ori, cfg.extra_audio_source, snap);
			if (session->start()) {
				started.push_back(std::move(session));
				any = true;
			}
		};

		if (cfg.orientation == MsrOrientation::Both) {
			want_vertical = true;
			launch(MsrOrientation::Horizontal);
		} else if (cfg.orientation == MsrOrientation::Vertical) {
			want_vertical = true;
		} else {
			launch(MsrOrientation::Horizontal);
		}
	}

	if (want_vertical) {
		auto *vc = MsrVerticalCanvas::instance();
		if (vc && vc->ensure((uint32_t)snap.vertical_width, (uint32_t)snap.vertical_height)) {
			auto session =
				std::make_unique<MsrSession>("MSR Vertical", MsrOrientation::Vertical, "", snap, true);
			if (session->start()) {
				started.push_back(std::move(session));
				any = true;
			}
		} else {
			obs_log(LOG_ERROR, "vertical canvas unavailable; skipped vertical recording");
		}
	}

	{
		std::lock_guard<std::mutex> lock(mutex_);
		sessions_ = std::move(started);
	}
	if (!any) {
		size_t enabled = 0;
		for (const auto &cfg : snap.sources) {
			if (cfg.enabled && !cfg.source_name.empty())
				enabled++;
		}
		obs_log(LOG_ERROR, "start produced no outputs (%zu enabled source(s) configured)", enabled);
	}
	notify_state();
	return any;
}

void MsrController::stop_all()
{
	std::vector<std::unique_ptr<MsrSession>> to_stop;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		to_stop.swap(sessions_);
		auto_started_from_record_ = false;
		auto_started_from_stream_ = false;
	}
	for (auto &s : to_stop) {
		if (s)
			s->stop();
	}
	notify_state();
}

bool MsrController::streaming() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &s : stream_sessions_) {
		if (s && s->active())
			return true;
	}
	return false;
}

uint64_t MsrController::stream_total_frames_min() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	uint64_t min_frames = UINT64_MAX;
	bool any = false;
	for (const auto &s : stream_sessions_) {
		if (!s || !s->active())
			continue;
		any = true;
		const uint64_t f = s->total_frames();
		if (f < min_frames)
			min_frames = f;
	}
	return any ? min_frames : 0;
}

std::vector<std::string> MsrController::active_stream_names() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	std::vector<std::string> out;
	for (const auto &s : stream_sessions_) {
		if (s && s->active())
			out.push_back(s->name());
	}
	return out;
}

bool MsrController::start_streams()
{
	stop_streams();

	MsrSettings snap;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		snap = settings_;
	}

	bool any = false;
	std::vector<std::unique_ptr<MsrStreamSession>> started;
	for (const auto &dest : snap.destinations) {
		if (!dest.enabled || dest.name.empty() || dest.server_url.empty())
			continue;
		auto session = std::make_unique<MsrStreamSession>(dest, snap);
		if (session->start()) {
			started.push_back(std::move(session));
			any = true;
		}
	}

	{
		std::lock_guard<std::mutex> lock(mutex_);
		stream_sessions_ = std::move(started);
	}
	if (!any) {
		size_t enabled = 0;
		for (const auto &d : snap.destinations) {
			if (d.enabled && !d.name.empty())
				enabled++;
		}
		obs_log(LOG_ERROR, "start_streams produced no outputs (%zu enabled destination(s))", enabled);
	}
	return any;
}

void MsrController::stop_streams()
{
	std::vector<std::unique_ptr<MsrStreamSession>> to_stop;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		to_stop.swap(stream_sessions_);
	}
	for (auto &s : to_stop) {
		if (s)
			s->stop();
	}
}

bool MsrController::toggle_streams()
{
	if (streaming()) {
		stop_streams();
		return false;
	}
	return start_streams();
}

bool MsrController::toggle()
{
	if (recording()) {
		stop_all();
		return false;
	}
	return start_all();
}

bool MsrController::paused() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	bool any = false;
	for (const auto &s : sessions_) {
		if (s && s->active()) {
			if (!s->paused())
				return false;
			any = true;
		}
	}
	return any;
}

bool MsrController::pause_all()
{
	std::vector<MsrSession *> targets;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (const auto &s : sessions_) {
			if (s && s->active())
				targets.push_back(s.get());
		}
	}
	bool ok = false;
	for (auto *s : targets) {
		if (s->pause())
			ok = true;
	}
	notify_state();
	return ok;
}

bool MsrController::resume_all()
{
	std::vector<MsrSession *> targets;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (const auto &s : sessions_) {
			if (s && s->active())
				targets.push_back(s.get());
		}
	}
	bool ok = false;
	for (auto *s : targets) {
		if (s->resume())
			ok = true;
	}
	notify_state();
	return ok;
}

bool MsrController::toggle_pause()
{
	if (!recording())
		return false;
	if (paused()) {
		resume_all();
		return false;
	}
	pause_all();
	return true;
}

bool MsrController::add_chapter(const std::string &name)
{
	std::vector<MsrSession *> targets;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (const auto &s : sessions_) {
			if (s && s->active())
				targets.push_back(s.get());
		}
	}
	if (targets.empty())
		return false;
	bool ok = false;
	for (auto *s : targets) {
		if (s->add_chapter(name))
			ok = true;
	}
	return ok;
}

bool MsrController::replaying() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &s : replay_sessions_) {
		if (s && s->active())
			return true;
	}
	return false;
}

bool MsrController::start_replays()
{
	stop_replays();

	MsrSettings snap;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		snap = settings_;
	}
	if (snap.output_folder.empty()) {
		obs_log(LOG_ERROR, "output folder is empty (replay)");
		return false;
	}

	bool any = false;
	bool want_vertical = false;
	std::vector<std::unique_ptr<MsrSession>> started;
	for (const auto &cfg : snap.sources) {
		if (!cfg.replay_enabled || cfg.source_name.empty())
			continue;
		auto launch = [&](MsrOrientation ori, bool vert_canvas) {
			auto session = std::make_unique<MsrSession>(cfg.source_name, ori, cfg.extra_audio_source, snap,
								    vert_canvas, MsrSessionKind::Replay);
			if (session->start()) {
				started.push_back(std::move(session));
				any = true;
			}
		};
		if (cfg.orientation == MsrOrientation::Both) {
			want_vertical = true;
			launch(MsrOrientation::Horizontal, false);
		} else if (cfg.orientation == MsrOrientation::Vertical) {
			want_vertical = true;
		} else {
			launch(MsrOrientation::Horizontal, false);
		}
	}
	if (want_vertical) {
		auto *vc = MsrVerticalCanvas::instance();
		if (vc && vc->ensure((uint32_t)snap.vertical_width, (uint32_t)snap.vertical_height)) {
			auto session = std::make_unique<MsrSession>("MSR Vertical", MsrOrientation::Vertical, "", snap,
								    true, MsrSessionKind::Replay);
			if (session->start()) {
				started.push_back(std::move(session));
				any = true;
			}
		} else {
			obs_log(LOG_ERROR, "vertical canvas unavailable; skipped vertical replay");
		}
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		replay_sessions_ = std::move(started);
	}
	if (any)
		obs_log(LOG_INFO, "replay buffers started for selected sources");
	else
		obs_log(LOG_INFO, "no sources selected for replay buffer");
	return any;
}

void MsrController::stop_replays()
{
	std::vector<std::unique_ptr<MsrSession>> to_stop;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		to_stop.swap(replay_sessions_);
	}
	for (auto &s : to_stop) {
		if (s)
			s->stop();
	}
}

bool MsrController::save_replays()
{
	std::vector<MsrSession *> targets;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (const auto &s : replay_sessions_) {
			if (s && s->active())
				targets.push_back(s.get());
		}
	}
	if (targets.empty())
		return false;
	bool ok = false;
	for (auto *s : targets) {
		if (s->save_replay())
			ok = true;
	}
	return ok;
}

void MsrController::sync_replays_to_settings()
{
	MsrSettings snap;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		snap = settings_;
	}
	bool any = false;
	for (const auto &cfg : snap.sources) {
		if (cfg.replay_enabled) {
			any = true;
			break;
		}
	}
	if (any)
		start_replays();
	else
		stop_replays();
}

void MsrController::on_obs_recording_started()
{
	MsrAutoStartTrigger mode;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		mode = settings_.auto_start;
	}
	if (mode != MsrAutoStartTrigger::Record && mode != MsrAutoStartTrigger::Both)
		return;
	if (!recording()) {
		if (!start_all())
			return;
		std::lock_guard<std::mutex> lock(mutex_);
		auto_started_from_record_ = true;
		obs_log(LOG_INFO, "auto-start: MSR recording started with OBS recording");
	} else {
		/* Already running from stream auto-start — also attribute to record (Both). */
		std::lock_guard<std::mutex> lock(mutex_);
		if (auto_started_from_stream_)
			auto_started_from_record_ = true;
	}
}

void MsrController::on_obs_recording_stopped()
{
	bool should_stop = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!auto_started_from_record_)
			return;
		auto_started_from_record_ = false;
		should_stop = !auto_started_from_stream_;
	}
	if (should_stop && recording()) {
		stop_all();
		obs_log(LOG_INFO, "auto-start: MSR recording stopped with OBS recording");
	}
}

void MsrController::on_obs_streaming_started()
{
	MsrAutoStartTrigger mode;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		mode = settings_.auto_start;
	}
	if (mode != MsrAutoStartTrigger::Stream && mode != MsrAutoStartTrigger::Both)
		return;
	if (!recording()) {
		if (!start_all())
			return;
		std::lock_guard<std::mutex> lock(mutex_);
		auto_started_from_stream_ = true;
		obs_log(LOG_INFO, "auto-start: MSR recording started with OBS streaming");
	} else {
		std::lock_guard<std::mutex> lock(mutex_);
		if (auto_started_from_record_)
			auto_started_from_stream_ = true;
	}
}

void MsrController::on_obs_streaming_stopped()
{
	bool should_stop = false;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!auto_started_from_stream_)
			return;
		auto_started_from_stream_ = false;
		should_stop = !auto_started_from_record_;
	}
	if (should_stop && recording()) {
		stop_all();
		obs_log(LOG_INFO, "auto-start: MSR recording stopped with OBS streaming");
	}
}

void MsrController::replay_hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	auto *self = static_cast<MsrController *>(data);
	if (self)
		self->save_replays();
}

void MsrController::hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	auto *self = static_cast<MsrController *>(data);
	if (self)
		self->toggle();
}

void MsrController::pause_hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	auto *self = static_cast<MsrController *>(data);
	if (self)
		self->toggle_pause();
}

void MsrController::chapter_hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	auto *self = static_cast<MsrController *>(data);
	if (self)
		self->add_chapter({});
}

void MsrController::stream_hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	auto *self = static_cast<MsrController *>(data);
	if (self)
		self->toggle_streams();
}

void MsrController::set_source_record_state_callback(StateCallback cb)
{
	std::lock_guard<std::mutex> lock(mutex_);
	source_record_state_cb_ = std::move(cb);
}

void MsrController::notify_source_record_state()
{
	StateCallback cb;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		cb = source_record_state_cb_;
	}
	const bool active = source_recording();
	if (cb)
		cb(active);
}

std::vector<std::string> MsrController::source_record_targets() const
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!settings_.source_record_sources.empty())
			return settings_.source_record_sources;
	}

	std::vector<std::string> found;
	std::string filter_name;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		filter_name = settings_.source_record_filter;
	}
	if (filter_name.empty())
		return found;

	struct EnumCtx {
		const char *filter_name;
		std::vector<std::string> *out;
	} ctx{filter_name.c_str(), &found};

	obs_enum_sources(
		[](void *param, obs_source_t *source) -> bool {
			auto *c = static_cast<EnumCtx *>(param);
			if (!source)
				return true;
			const obs_source_type t = obs_source_get_type(source);
			if (t != OBS_SOURCE_TYPE_INPUT && t != OBS_SOURCE_TYPE_SCENE)
				return true;
			obs_source_t *f = obs_source_get_filter_by_name(source, c->filter_name);
			if (f) {
				const char *n = obs_source_get_name(source);
				if (n && *n)
					c->out->emplace_back(n);
				obs_source_release(f);
			}
			return true;
		},
		&ctx);
	return found;
}

bool MsrController::source_recording() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	for (const auto &session : source_record_sessions_)
		if (session && session->active())
			return true;
	return false;
}

namespace {

std::string windows_safe_source_label(const std::string &name)
{
	std::string out;
	out.reserve(name.size());
	for (unsigned char c : name) {
		if (c < 32 || std::strchr("<>:\"/|?*", (char)c))
			continue;
		out.push_back((char)c);
	}
	while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
		out.pop_back();
	if (out.empty())
		out = "source";
	return out;
}

/** Exeldro Source Record / OBS os_generate_formatted_filename tokens.
 *  Keep Source Record on the same Output pattern as MSR's ISO recordings. */
std::string source_record_filename_pattern(std::string pattern, const std::string &source_name)
{
	const std::string source = windows_safe_source_label(source_name);
	const std::pair<const char *, const char *> tokens[] = {
		{"{source}", source.c_str()},
		{"{orientation}", ""},
		{"{date}", "%CCYY-%MM-%DD"},
		{"{time}", "%I-%M-%S %p"},
	};
	for (const auto &token : tokens) {
		size_t pos = 0;
		while ((pos = pattern.find(token.first, pos)) != std::string::npos) {
			pattern.replace(pos, std::strlen(token.first), token.second);
			pos += std::strlen(token.second);
		}
	}
	return pattern;
}

bool update_source_record_output(obs_source_t *filter, const std::string &path, const std::string &pattern,
				 const std::string &container)
{
	if (!filter)
		return false;
	obs_data_t *settings = obs_source_get_settings(filter);
	if (!settings)
		return false;
	obs_data_set_string(settings, "path", path.c_str());
	obs_data_set_string(settings, "filename_formatting", pattern.c_str());
	obs_data_set_string(settings, "rec_format", container.c_str());
	obs_source_update(filter, settings);
	obs_data_release(settings);
	return true;
}

} // namespace

size_t MsrController::apply_source_record_filename_formats()
{
	std::string filter_name;
	std::string output_folder;
	std::string filename_pattern;
	std::string container;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		filter_name = settings_.source_record_filter;
		output_folder = settings_.output_folder;
		filename_pattern = settings_.filename_pattern;
		container = settings_.container;
	}
	if (filter_name.empty() || output_folder.empty())
		return 0;
	if (filename_pattern.empty())
		filename_pattern = "{source} {date} {time}";
	if (container != "mp4")
		container = "mkv";
	const auto targets = source_record_targets();
	size_t ok_n = 0;
	for (const auto &name : targets) {
		obs_source_t *src = obs_get_source_by_name(name.c_str());
		if (!src)
			continue;
		obs_source_t *f = obs_source_get_filter_by_name(src, filter_name.c_str());
		obs_source_release(src);
		if (!f)
			continue;
		const std::string pattern = source_record_filename_pattern(filename_pattern, name);
		if (update_source_record_output(f, output_folder, pattern, container)) {
			obs_log(LOG_INFO, "source record: output on '%s' uses dock Output settings", name.c_str());
			ok_n++;
		}
		obs_source_release(f);
	}
	return ok_n;
}

size_t MsrController::apply_source_record_audio_settings()
{
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!source_record_sessions_active_)
			return 0;
	}
	stop_source_recording_outputs();
	const size_t count = start_source_recording_outputs();
	notify_source_record_state();
	return count;
}

bool MsrController::set_source_recording(bool enabled)
{
	if (!enabled) {
		stop_source_recording_outputs();
		notify_source_record_state();
		return true;
	}
	stop_source_recording_outputs();
	const size_t started = start_source_recording_outputs();
	obs_log(LOG_INFO, "MSR private audio ISO record started on %zu source(s); no mixer changes", started);
	notify_source_record_state();
	return started > 0;
}

void MsrController::stop_source_recording_outputs()
{
	std::vector<std::unique_ptr<MsrSession>> sessions;
	MsrSettings snap;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		sessions = std::move(source_record_sessions_);
		source_record_sessions_.clear();
		source_record_sessions_active_ = false;
		snap = settings_;
	}
	for (auto &session : sessions) {
		if (session)
			session->stop();
	}
	MsrSourceRecordAudio::instance().stop();
	for (const auto &name : source_record_targets()) {
		obs_source_t *src = obs_get_source_by_name(name.c_str());
		if (src) {
			obs_source_t *f = obs_source_get_filter_by_name(src, snap.source_record_filter.c_str());
			obs_source_set_enabled(f, false);
			obs_data_t *settings = obs_data_create();
			obs_data_set_int(settings, "record_mode", 0);
			obs_source_update(f, settings);
			obs_data_release(settings);
			obs_source_release(f);
		}
		obs_source_release(src);
	}
}

size_t MsrController::start_source_recording_outputs()
{
	MsrSettings snap;
	std::vector<std::string> targets;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		snap = settings_;
	}
	targets = source_record_targets();
	if (snap.output_folder.empty())
		return 0;
	std::vector<std::unique_ptr<MsrSession>> started;
	for (const std::string &name : targets) {
		const std::string audio = source_record_audio_for(snap, name);
		const char *chosen = audio.empty() ? name.c_str() : audio.c_str();
		obs_source_t *sel = obs_get_source_by_name(chosen);
		const bool has_audio = sel && (obs_source_get_output_flags(sel) & OBS_SOURCE_AUDIO);
		if (sel)
			obs_source_release(sel);
		if (!has_audio) {
			obs_log(LOG_WARNING, "ISO audio: '%s' has no audio; skipped silent ISO", chosen);
			continue;
		}
		auto session = std::make_unique<MsrSession>(name, MsrOrientation::Horizontal, audio, snap, false,
							    MsrSessionKind::Record);
		if (session->start()) {
			obs_log(LOG_INFO, "ISO audio: '%s' records only '%s' (private audio encoder)", name.c_str(),
				chosen);
			started.push_back(std::move(session));
		}
	}
	std::lock_guard<std::mutex> lock(mutex_);
	source_record_sessions_ = std::move(started);
	source_record_sessions_active_ = !source_record_sessions_.empty();
	return source_record_sessions_.size();
}

bool MsrController::toggle_source_recording()
{
	return set_source_recording(!source_recording());
}

void MsrController::source_record_hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (!pressed)
		return;
	auto *self = static_cast<MsrController *>(data);
	if (self)
		self->toggle_source_recording();
}

void MsrController::register_hotkey()
{
	if (hotkey_id_ == OBS_INVALID_HOTKEY_ID) {
		hotkey_id_ = obs_hotkey_register_frontend("msr.toggle", "Multi Source Record: Start/Stop",
							  hotkey_pressed, this);
	}
	if (pause_hotkey_id_ == OBS_INVALID_HOTKEY_ID) {
		pause_hotkey_id_ = obs_hotkey_register_frontend("msr.pause", "Multi Source Record: Pause/Resume",
								pause_hotkey_pressed, this);
	}
	if (stream_hotkey_id_ == OBS_INVALID_HOTKEY_ID) {
		stream_hotkey_id_ = obs_hotkey_register_frontend("msr.stream", "Multi Source Record: Start/Stop Stream",
								 stream_hotkey_pressed, this);
	}
	if (replay_hotkey_id_ == OBS_INVALID_HOTKEY_ID) {
		replay_hotkey_id_ = obs_hotkey_register_frontend("msr.save_replay", "Multi Source Record: Save Clip",
								 replay_hotkey_pressed, this);
		/* Default Stream Deck binding when none saved yet: Ctrl+Alt+Shift+F9. */
		if (replay_hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
			obs_data_array_t *existing = obs_hotkey_save(replay_hotkey_id_);
			const size_t n = existing ? obs_data_array_count(existing) : 0;
			if (existing)
				obs_data_array_release(existing);
			if (n == 0) {
				obs_key_combination_t combo = {};
				combo.key = OBS_KEY_F9;
				combo.modifiers = INTERACT_CONTROL_KEY | INTERACT_ALT_KEY | INTERACT_SHIFT_KEY;
				obs_hotkey_load_bindings(replay_hotkey_id_, &combo, 1);
			}
		}
	}
	if (chapter_hotkey_id_ == OBS_INVALID_HOTKEY_ID) {
		chapter_hotkey_id_ = obs_hotkey_register_frontend("msr.chapter", "Multi Source Record: Add Chapter",
								  chapter_hotkey_pressed, this);
	}
	if (source_record_hotkey_id_ == OBS_INVALID_HOTKEY_ID) {
		source_record_hotkey_id_ = obs_hotkey_register_frontend(
			"msr.source_record", "Multi Source Record: Record All Sources (Source Record filters)",
			source_record_hotkey_pressed, this);
	}
}

void MsrController::unregister_hotkey()
{
	if (hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
		obs_hotkey_unregister(hotkey_id_);
		hotkey_id_ = OBS_INVALID_HOTKEY_ID;
	}
	if (pause_hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
		obs_hotkey_unregister(pause_hotkey_id_);
		pause_hotkey_id_ = OBS_INVALID_HOTKEY_ID;
	}
	if (chapter_hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
		obs_hotkey_unregister(chapter_hotkey_id_);
		chapter_hotkey_id_ = OBS_INVALID_HOTKEY_ID;
	}
	if (stream_hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
		obs_hotkey_unregister(stream_hotkey_id_);
		stream_hotkey_id_ = OBS_INVALID_HOTKEY_ID;
	}
	if (replay_hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
		obs_hotkey_unregister(replay_hotkey_id_);
		replay_hotkey_id_ = OBS_INVALID_HOTKEY_ID;
	}
	if (source_record_hotkey_id_ != OBS_INVALID_HOTKEY_ID) {
		obs_hotkey_unregister(source_record_hotkey_id_);
		source_record_hotkey_id_ = OBS_INVALID_HOTKEY_ID;
	}
}

void MsrController::ws_start(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->start_all();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "recording", self && self->recording());
	obs_data_set_bool(response_data, "paused", self && self->paused());
}

void MsrController::ws_stop(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	if (self)
		self->stop_all();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "recording", false);
	obs_data_set_bool(response_data, "paused", false);
}

void MsrController::ws_toggle(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool rec = self && self->toggle();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "recording", rec);
	obs_data_set_bool(response_data, "paused", self && self->paused());
}

void MsrController::ws_pause(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->pause_all();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "recording", self && self->recording());
	obs_data_set_bool(response_data, "paused", self && self->paused());
}

void MsrController::ws_resume(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->resume_all();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "recording", self && self->recording());
	obs_data_set_bool(response_data, "paused", self && self->paused());
}

void MsrController::ws_toggle_pause(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool now_paused = self && self->toggle_pause();
	obs_data_set_bool(response_data, "success", self && self->recording());
	obs_data_set_bool(response_data, "recording", self && self->recording());
	obs_data_set_bool(response_data, "paused", now_paused || (self && self->paused()));
}

void MsrController::ws_add_chapter(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	auto *self = static_cast<MsrController *>(priv);
	std::string name;
	if (request_data) {
		const char *n = obs_data_get_string(request_data, "name");
		if (n && *n)
			name = n;
	}
	bool ok = self && self->add_chapter(name);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "recording", self && self->recording());
	obs_data_set_bool(response_data, "paused", self && self->paused());
}

void MsrController::ws_status(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool rec = self && self->recording();
	bool paused = self && self->paused();
	bool streaming = self && self->streaming();
	bool replaying = self && self->replaying();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "recording", rec);
	obs_data_set_bool(response_data, "paused", paused);
	obs_data_set_bool(response_data, "streaming", streaming);
	obs_data_set_bool(response_data, "replaying", replaying);
	obs_data_set_bool(response_data, "source_recording", self && self->source_recording());
	obs_data_array_t *arr = obs_data_array_create();
	if (self) {
		for (const auto &path : self->active_outputs()) {
			obs_data_t *item = obs_data_create();
			obs_data_set_string(item, "path", path.c_str());
			obs_data_array_push_back(arr, item);
			obs_data_release(item);
		}
	}
	obs_data_set_array(response_data, "outputs", arr);
	obs_data_array_release(arr);
	obs_data_array_t *sarr = obs_data_array_create();
	if (self) {
		for (const auto &name : self->active_stream_names()) {
			obs_data_t *item = obs_data_create();
			obs_data_set_string(item, "name", name.c_str());
			obs_data_array_push_back(sarr, item);
			obs_data_release(item);
		}
	}
	obs_data_set_array(response_data, "streams", sarr);
	obs_data_array_release(sarr);
}

void MsrController::ws_get_settings(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	if (!self) {
		obs_data_set_bool(response_data, "success", false);
		return;
	}
	MsrSettings s = self->settings();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_string(response_data, "output_folder", s.output_folder.c_str());
	obs_data_set_string(response_data, "filename_pattern", s.filename_pattern.c_str());
	obs_data_set_string(response_data, "container", s.container.c_str());
	obs_data_set_string(response_data, "video_encoder", s.video_encoder.c_str());
	obs_data_set_int(response_data, "video_bitrate_kbps", s.video_bitrate_kbps);
	obs_data_set_int(response_data, "audio_bitrate_kbps", s.audio_bitrate_kbps);
	obs_data_set_int(response_data, "vertical_width", s.vertical_width);
	obs_data_set_int(response_data, "vertical_height", s.vertical_height);
	obs_data_set_int(response_data, "vertical_transition_ms", s.vertical_transition_ms);
	obs_data_set_string(response_data, "auto_start", auto_start_token(s.auto_start));
	obs_data_set_bool(response_data, "replay_enabled", s.replay_enabled);
	obs_data_set_int(response_data, "replay_seconds", s.replay_seconds);
	obs_data_set_string(response_data, "split_mode", split_mode_token(s.split_mode));
	obs_data_set_int(response_data, "split_time_min", s.split_time_min);
	obs_data_set_int(response_data, "split_size_mb", s.split_size_mb);
	obs_data_array_t *arr = obs_data_array_create();
	for (const auto &cfg : s.sources) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "source_name", cfg.source_name.c_str());
		obs_data_set_bool(item, "enabled", cfg.enabled);
		obs_data_set_bool(item, "replay_enabled", cfg.replay_enabled);
		obs_data_set_int(item, "orientation", static_cast<int>(cfg.orientation));
		obs_data_set_string(item, "extra_audio_source", cfg.extra_audio_source.c_str());
		obs_data_array_push_back(arr, item);
		obs_data_release(item);
	}
	obs_data_set_array(response_data, "sources", arr);
	obs_data_array_release(arr);
	obs_data_array_t *darr = obs_data_array_create();
	for (const auto &d : s.destinations) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", d.name.c_str());
		obs_data_set_bool(item, "enabled", d.enabled);
		obs_data_set_int(item, "orientation", static_cast<int>(d.orientation));
		obs_data_set_string(item, "orientation_name", orientation_token(d.orientation));
		obs_data_set_string(item, "server_url", d.server_url.c_str());
		obs_data_set_bool(item, "stream_key_set", !d.stream_key.empty());
		obs_data_set_string(item, "stream_key_masked", mask_stream_key(d.stream_key).c_str());
		obs_data_set_int(item, "video_bitrate_kbps", d.video_bitrate_kbps);
		obs_data_set_int(item, "audio_bitrate_kbps", d.audio_bitrate_kbps);
		obs_data_set_int(item, "audio_track_mask", (long long)d.audio_track_mask);
		obs_data_set_string(item, "vertical_audio_mode", vertical_audio_mode_token(d.vertical_audio_mode));
		{
			obs_data_array_t *tracks = obs_data_array_create();
			for (int ti = 0; ti < 6; ti++) {
				if (d.audio_track_mask & (1u << ti)) {
					obs_data_t *tv = obs_data_create();
					obs_data_set_int(tv, "track", ti + 1);
					obs_data_array_push_back(tracks, tv);
					obs_data_release(tv);
				}
			}
			obs_data_set_array(item, "audio_tracks", tracks);
			obs_data_array_release(tracks);
		}
		obs_data_array_push_back(darr, item);
		obs_data_release(item);
	}
	obs_data_set_array(response_data, "destinations", darr);
	obs_data_array_release(darr);
	obs_data_set_string(response_data, "source_record_filter", s.source_record_filter.c_str());
	obs_data_array_t *sr_arr = obs_data_array_create();
	for (const auto &name : s.source_record_sources) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "source_name", name.c_str());
		obs_data_array_push_back(sr_arr, item);
		obs_data_release(item);
	}
	obs_data_set_array(response_data, "source_record_sources", sr_arr);
	obs_data_array_release(sr_arr);
	obs_data_set_bool(response_data, "source_recording", self->source_recording());
}

void MsrController::ws_configure(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	auto *self = static_cast<MsrController *>(priv);
	if (!self || !request_data) {
		obs_data_set_bool(response_data, "success", false);
		return;
	}
	MsrSettings s = self->settings();
	if (obs_data_has_user_value(request_data, "output_folder"))
		s.output_folder = obs_data_get_string(request_data, "output_folder");
	if (obs_data_has_user_value(request_data, "filename_pattern")) {
		const char *p = obs_data_get_string(request_data, "filename_pattern");
		if (p && *p)
			s.filename_pattern = p;
	}
	if (obs_data_has_user_value(request_data, "container")) {
		const char *c = obs_data_get_string(request_data, "container");
		if (c && *c)
			s.container = c;
	}
	if (obs_data_has_user_value(request_data, "video_encoder")) {
		const char *e = obs_data_get_string(request_data, "video_encoder");
		if (e && *e)
			s.video_encoder = e;
	}
	if (obs_data_has_user_value(request_data, "video_bitrate_kbps"))
		s.video_bitrate_kbps = (int)obs_data_get_int(request_data, "video_bitrate_kbps");
	if (obs_data_has_user_value(request_data, "audio_bitrate_kbps"))
		s.audio_bitrate_kbps = (int)obs_data_get_int(request_data, "audio_bitrate_kbps");
	if (obs_data_has_user_value(request_data, "vertical_width"))
		s.vertical_width = (int)obs_data_get_int(request_data, "vertical_width");
	if (obs_data_has_user_value(request_data, "vertical_height"))
		s.vertical_height = (int)obs_data_get_int(request_data, "vertical_height");
	if (obs_data_has_user_value(request_data, "vertical_transition_ms"))
		s.vertical_transition_ms = (int)obs_data_get_int(request_data, "vertical_transition_ms");
	if (obs_data_has_user_value(request_data, "auto_start"))
		s.auto_start = parse_auto_start_token(obs_data_get_string(request_data, "auto_start"),
						      (int)obs_data_get_int(request_data, "auto_start"));
	if (obs_data_has_user_value(request_data, "replay_enabled"))
		s.replay_enabled = obs_data_get_bool(request_data, "replay_enabled");
	if (obs_data_has_user_value(request_data, "replay_seconds"))
		s.replay_seconds = (int)obs_data_get_int(request_data, "replay_seconds");
	if (s.replay_seconds < 5)
		s.replay_seconds = 5;
	if (s.replay_seconds > 300)
		s.replay_seconds = 300;
	if (obs_data_has_user_value(request_data, "split_mode"))
		s.split_mode = parse_split_mode_token(obs_data_get_string(request_data, "split_mode"),
						      (int)obs_data_get_int(request_data, "split_mode"));
	if (obs_data_has_user_value(request_data, "split_time_min"))
		s.split_time_min = (int)obs_data_get_int(request_data, "split_time_min");
	if (obs_data_has_user_value(request_data, "split_size_mb"))
		s.split_size_mb = (int)obs_data_get_int(request_data, "split_size_mb");
	if (obs_data_has_user_value(request_data, "source_record_filter")) {
		const char *fn = obs_data_get_string(request_data, "source_record_filter");
		if (fn && *fn)
			s.source_record_filter = fn;
	}
	if (obs_data_has_user_value(request_data, "source_record_sources")) {
		s.source_record_sources.clear();
		obs_data_array_t *sr_in = obs_data_get_array(request_data, "source_record_sources");
		if (sr_in) {
			const size_t n = obs_data_array_count(sr_in);
			for (size_t i = 0; i < n; i++) {
				obs_data_t *item = obs_data_array_item(sr_in, i);
				const char *name = obs_data_get_string(item, "source_name");
				if ((!name || !*name) && obs_data_has_user_value(item, "name"))
					name = obs_data_get_string(item, "name");
				if (name && *name)
					s.source_record_sources.emplace_back(name);
				obs_data_release(item);
			}
			obs_data_array_release(sr_in);
		}
	}

	obs_data_array_t *arr = obs_data_get_array(request_data, "sources");
	if (arr) {
		s.sources.clear();
		const size_t n = obs_data_array_count(arr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(arr, i);
			MsrSourceConfig cfg;
			cfg.source_name = obs_data_get_string(item, "source_name");
			cfg.enabled = obs_data_get_bool(item, "enabled");
			if (obs_data_has_user_value(item, "replay_enabled"))
				cfg.replay_enabled = obs_data_get_bool(item, "replay_enabled");
			cfg.orientation = parse_orientation_token(obs_data_get_string(item, "orientation"),
								  (int)obs_data_get_int(item, "orientation"));
			cfg.extra_audio_source = obs_data_get_string(item, "extra_audio_source");
			if (cfg.extra_audio_source == cfg.source_name)
				cfg.extra_audio_source.clear();
			if (!cfg.source_name.empty())
				s.sources.push_back(cfg);
			obs_data_release(item);
		}
		obs_data_array_release(arr);
	}

	/* If configure sets global replay_enabled without per-source flags, migrate. */
	{
		bool any_src = false;
		for (const auto &cfg : s.sources) {
			if (cfg.replay_enabled) {
				any_src = true;
				break;
			}
		}
		if (s.replay_enabled && !any_src) {
			for (auto &cfg : s.sources) {
				if (cfg.enabled)
					cfg.replay_enabled = true;
			}
		}
		s.replay_enabled = false;
		for (const auto &cfg : s.sources) {
			if (cfg.replay_enabled) {
				s.replay_enabled = true;
				break;
			}
		}
	}

	obs_data_array_t *darr = obs_data_get_array(request_data, "destinations");
	if (darr) {
		std::vector<MsrStreamDestination> prev = s.destinations;
		s.destinations.clear();
		const size_t n = obs_data_array_count(darr);
		for (size_t i = 0; i < n; i++) {
			obs_data_t *item = obs_data_array_item(darr, i);
			MsrStreamDestination d;
			d.name = obs_data_get_string(item, "name");
			d.enabled = obs_data_get_bool(item, "enabled");
			d.orientation = parse_orientation_token(obs_data_get_string(item, "orientation"),
								(int)obs_data_get_int(item, "orientation"));
			if (d.orientation == MsrOrientation::Both)
				d.orientation = MsrOrientation::Horizontal;
			d.server_url = obs_data_get_string(item, "server_url");
			/* Preserve prior key when stream_key is omitted from the payload. */
			std::string prior_key;
			for (const auto &p : prev) {
				if (p.name == d.name) {
					prior_key = p.stream_key;
					break;
				}
			}
			if (obs_data_has_user_value(item, "stream_key"))
				d.stream_key = obs_data_get_string(item, "stream_key");
			else
				d.stream_key = prior_key;
			if (obs_data_has_user_value(item, "video_bitrate_kbps"))
				d.video_bitrate_kbps = (int)obs_data_get_int(item, "video_bitrate_kbps");
			if (obs_data_has_user_value(item, "audio_bitrate_kbps"))
				d.audio_bitrate_kbps = (int)obs_data_get_int(item, "audio_bitrate_kbps");
			if (obs_data_has_user_value(item, "audio_track_mask"))
				d.audio_track_mask = (uint32_t)obs_data_get_int(item, "audio_track_mask");
			if (d.audio_track_mask == 0)
				d.audio_track_mask = 1u;
			d.vertical_audio_mode = parse_vertical_audio_mode(obs_data_get_string(item, "vertical_audio_mode"));
			if (!d.name.empty())
				s.destinations.push_back(d);
			obs_data_release(item);
		}
		obs_data_array_release(darr);
	}

	self->set_settings(s);
	if (auto *vc = MsrVerticalCanvas::instance())
		vc->set_transition_ms(s.vertical_transition_ms);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "recording", self->recording());
	obs_data_set_bool(response_data, "streaming", self->streaming());
	obs_data_set_bool(response_data, "replaying", self->replaying());
}

void MsrController::ws_start_stream(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->start_streams();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "streaming", self && self->streaming());
}

void MsrController::ws_stop_stream(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	if (self)
		self->stop_streams();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "streaming", false);
}

void MsrController::ws_toggle_stream(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool streaming = self && self->toggle_streams();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "streaming", streaming);
}

void MsrController::ws_save_replay(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->save_replays();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "replaying", self && self->replaying());
}

void MsrController::ws_start_replay(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	/* Start buffers for sources already marked replay_enabled (does not change selection). */
	bool ok = self && self->start_replays();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "replaying", self && self->replaying());
}

void MsrController::ws_stop_replay(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	if (self)
		self->stop_replays();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "replaying", false);
}

void MsrController::ws_vertical_add_source(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *name = request_data ? obs_data_get_string(request_data, "source_name") : nullptr;
	obs_data_set_bool(response_data, "success", false);
	if (!name || !*name)
		return;
	auto *vc = MsrVerticalCanvas::instance();
	if (!vc)
		return;
	auto *c = MsrController::instance();
	int w = 1080, h = 1920;
	if (c) {
		auto s = c->settings();
		w = s.vertical_width;
		h = s.vertical_height;
	}
	vc->ensure((uint32_t)w, (uint32_t)h);
	const bool ok = vc->add_existing_source(name);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_string(response_data, "source_name", name);
}

void MsrController::ws_vertical_status(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);
	auto *vc = MsrVerticalCanvas::instance();
	obs_data_set_bool(response_data, "ready", vc && vc->ready());
	if (!vc)
		return;
	obs_data_set_int(response_data, "width", vc->width());
	obs_data_set_int(response_data, "height", vc->height());
	obs_data_set_string(response_data, "followed_scene", vc->followed_scene_name().c_str());
	obs_data_set_int(response_data, "transition_ms", vc->transition_ms());
	obs_data_array_t *scenes = obs_data_array_create();
	for (const auto &n : vc->list_scenes()) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", n.c_str());
		obs_data_array_push_back(scenes, item);
		obs_data_release(item);
	}
	obs_data_set_array(response_data, "scenes", scenes);
	obs_data_array_release(scenes);

	obs_source_t *prog = vc->program_source();
	if (prog) {
		obs_data_set_string(response_data, "program_scene", obs_source_get_name(prog));
		obs_source_release(prog);
	}

	obs_data_array_t *items = obs_data_array_create();
	obs_scene_t *scene = vc->program_scene();
	if (scene) {
		auto cb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
			auto *arr = static_cast<obs_data_array_t *>(param);
			obs_source_t *src = obs_sceneitem_get_source(item);
			obs_data_t *row = obs_data_create();
			obs_data_set_string(row, "name", obs_source_get_name(src));
			obs_data_set_bool(row, "visible", obs_sceneitem_visible(item));
			obs_data_set_bool(row, "audio_enabled", MsrVerticalAudioMix::source_audio_enabled(src));
			{
				auto *vc2 = MsrVerticalCanvas::instance();
				const char *nm = obs_source_get_name(src);
				obs_data_set_bool(row, "hide_horizontal", vc2 && nm && vc2->item_hide_horizontal(nm));
			}
			vec2 pos;
			obs_sceneitem_get_pos(item, &pos);
			obs_data_set_double(row, "pos_x", pos.x);
			obs_data_set_double(row, "pos_y", pos.y);
			vec2 scale;
			obs_sceneitem_get_scale(item, &scale);
			obs_data_set_double(row, "scale_x", scale.x);
			obs_data_set_double(row, "scale_y", scale.y);
			vec2 bounds;
			obs_sceneitem_get_bounds(item, &bounds);
			obs_data_set_double(row, "bounds_x", bounds.x);
			obs_data_set_double(row, "bounds_y", bounds.y);
			obs_data_set_int(row, "bounds_type", (int)obs_sceneitem_get_bounds_type(item));
			obs_data_set_int(row, "bounds_align", (int)obs_sceneitem_get_bounds_alignment(item));
			obs_data_set_bool(row, "selected", obs_sceneitem_selected(item));
			{
				auto *vc3 = MsrVerticalCanvas::instance();
				const char *nm3 = obs_source_get_name(src);
				double z3 = 2.0;
				const bool f3 = vc3 && nm3 && vc3->item_follow_mouse(nm3, &z3);
				obs_data_set_bool(row, "follow_mouse", f3);
				obs_data_set_double(row, "follow_zoom", z3);
			}
			obs_data_set_int(row, "source_width", (int)obs_source_get_width(src));
			obs_data_set_int(row, "source_height", (int)obs_source_get_height(src));
			/* Visible content corners via draw_transform (canvas space). */
			{
				matrix4 draw;
				obs_sceneitem_get_draw_transform(item, &draw);
				const float sw = (float)obs_source_get_width(src);
				const float sh = (float)obs_source_get_height(src);
				vec3 tl, br;
				vec3_set(&tl, 0.0f, 0.0f, 0.0f);
				vec3_set(&br, sw, sh, 0.0f);
				vec3_transform(&tl, &tl, &draw);
				vec3_transform(&br, &br, &draw);
				obs_data_set_double(row, "content_x0", tl.x);
				obs_data_set_double(row, "content_y0", tl.y);
				obs_data_set_double(row, "content_x1", br.x);
				obs_data_set_double(row, "content_y1", br.y);
				matrix4 box;
				obs_sceneitem_get_box_transform(item, &box);
				vec3 b0, b1;
				vec3_set(&b0, 0.0f, 0.0f, 0.0f);
				vec3_set(&b1, 1.0f, 1.0f, 0.0f);
				vec3_transform(&b0, &b0, &box);
				vec3_transform(&b1, &b1, &box);
				obs_data_set_double(row, "box_x0", b0.x);
				obs_data_set_double(row, "box_y0", b0.y);
				obs_data_set_double(row, "box_x1", b1.x);
				obs_data_set_double(row, "box_y1", b1.y);
			}
			obs_data_array_push_back(arr, row);
			obs_data_release(row);
			return true;
		};
		obs_scene_enum_items(scene, cb, items);
		obs_scene_release(scene);
	}
	obs_data_set_array(response_data, "sources", items);
	obs_data_array_release(items);
	obs_data_set_bool(response_data, "success", true);
}

void MsrController::ws_vertical_set_item(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	obs_data_set_bool(response_data, "success", false);
	const char *name = request_data ? obs_data_get_string(request_data, "source_name") : nullptr;
	if (!name || !*name)
		return;
	auto *vc = MsrVerticalCanvas::instance();
	if (!vc)
		return;
	bool ok = true;
	if (obs_data_has_user_value(request_data, "visible"))
		ok = vc->set_item_visible(name, obs_data_get_bool(request_data, "visible")) && ok;
	if (obs_data_has_user_value(request_data, "audio_enabled"))
		ok = vc->set_item_audio_enabled(name, obs_data_get_bool(request_data, "audio_enabled")) && ok;
	if (obs_data_has_user_value(request_data, "hide_horizontal"))
		ok = vc->set_item_hide_horizontal(name, obs_data_get_bool(request_data, "hide_horizontal")) && ok;
	if (obs_data_has_user_value(request_data, "follow_mouse") ||
	    obs_data_has_user_value(request_data, "follow_zoom")) {
		const bool has_enable = obs_data_has_user_value(request_data, "follow_mouse");
		const bool enable = has_enable && obs_data_get_bool(request_data, "follow_mouse");
		const bool has_zoom = obs_data_has_user_value(request_data, "follow_zoom");
		const double zoom = has_zoom ? obs_data_get_double(request_data, "follow_zoom") : 2.0;
		ok = vc->set_item_follow_mouse(name, has_enable ? &enable : nullptr, has_zoom ? &zoom : nullptr) && ok;
	}
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_string(response_data, "source_name", name);
	obs_data_set_bool(response_data, "visible", vc->item_visible(name));
	obs_data_set_bool(response_data, "audio_enabled", vc->item_audio_enabled(name));
	obs_data_set_bool(response_data, "hide_horizontal", vc->item_hide_horizontal(name));
	{
		double z = 2.0;
		obs_data_set_bool(response_data, "follow_mouse", vc->item_follow_mouse(name, &z));
		obs_data_set_double(response_data, "follow_zoom", z);
	}
}

void MsrController::ws_vertical_set_layout(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	obs_data_set_bool(response_data, "success", false);
	const char *name = request_data ? obs_data_get_string(request_data, "source_name") : nullptr;
	if (!name || !*name)
		return;
	auto *vc = MsrVerticalCanvas::instance();
	if (!vc)
		return;
	const float x = (float)obs_data_get_double(request_data, "x");
	const float y = (float)obs_data_get_double(request_data, "y");
	const float bw = (float)obs_data_get_double(request_data, "bounds_w");
	const float bh = (float)obs_data_get_double(request_data, "bounds_h");
	int bt = (int)OBS_BOUNDS_SCALE_INNER;
	if (obs_data_has_user_value(request_data, "bounds_type"))
		bt = (int)obs_data_get_int(request_data, "bounds_type");
	const bool ok = vc->set_item_layout(name, x, y, bw, bh, (obs_bounds_type)bt);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_string(response_data, "source_name", name);
}

void MsrController::ws_vertical_fit(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	obs_data_set_bool(response_data, "success", false);
	const char *name = request_data ? obs_data_get_string(request_data, "source_name") : nullptr;
	if (!name || !*name)
		return;
	auto *vc = MsrVerticalCanvas::instance();
	if (!vc)
		return;
	const bool ok = vc->fit_source(name);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_string(response_data, "source_name", name);
}

void MsrController::ws_vertical_select(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	obs_data_set_bool(response_data, "success", false);
	const char *name = request_data ? obs_data_get_string(request_data, "source_name") : nullptr;
	if (!name || !*name)
		return;
	auto *vc = MsrVerticalCanvas::instance();
	if (!vc)
		return;
	const bool exclusive = !request_data || !obs_data_has_user_value(request_data, "exclusive") ||
			       obs_data_get_bool(request_data, "exclusive");
	const bool ok = vc->select_source(name, exclusive);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_string(response_data, "source_name", name);
}

void MsrController::ws_source_record_status(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	obs_data_set_bool(response_data, "success", self != nullptr);
	obs_data_set_bool(response_data, "source_recording", self && self->source_recording());
	obs_data_array_t *arr = obs_data_array_create();
	if (self) {
		MsrSettings s = self->settings();
		obs_data_set_string(response_data, "filter", s.source_record_filter.c_str());
		for (const auto &name : self->source_record_targets()) {
			obs_data_t *item = obs_data_create();
			obs_data_set_string(item, "source_name", name.c_str());
			bool en = false;
			obs_source_t *src = obs_get_source_by_name(name.c_str());
			if (src) {
				obs_source_t *f = obs_source_get_filter_by_name(src, s.source_record_filter.c_str());
				if (f) {
					en = obs_source_enabled(f);
					obs_source_release(f);
				}
				obs_source_release(src);
			}
			obs_data_set_bool(item, "recording", en);
			obs_data_array_push_back(arr, item);
			obs_data_release(item);
		}
	}
	obs_data_set_array(response_data, "sources", arr);
	obs_data_array_release(arr);
}

void MsrController::ws_start_source_record(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->set_source_recording(true);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "source_recording", self && self->source_recording());
}

void MsrController::ws_stop_source_record(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->set_source_recording(false);
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "source_recording", self && self->source_recording());
}

void MsrController::ws_toggle_source_record(obs_data_t *request_data, obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	auto *self = static_cast<MsrController *>(priv);
	bool ok = self && self->toggle_source_recording();
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_bool(response_data, "source_recording", self && self->source_recording());
}

void MsrController::register_websocket()
{
	ws_vendor_ = obs_websocket_register_vendor("obs-multi-source-record");
	if (!ws_vendor_) {
		obs_log(LOG_WARNING, "obs-websocket not available; Stream Deck vendor requests disabled");
		return;
	}
	obs_websocket_vendor_register_request(ws_vendor_, "start", ws_start, this);
	obs_websocket_vendor_register_request(ws_vendor_, "stop", ws_stop, this);
	obs_websocket_vendor_register_request(ws_vendor_, "toggle", ws_toggle, this);
	obs_websocket_vendor_register_request(ws_vendor_, "status", ws_status, this);
	obs_websocket_vendor_register_request(ws_vendor_, "pause", ws_pause, this);
	obs_websocket_vendor_register_request(ws_vendor_, "resume", ws_resume, this);
	obs_websocket_vendor_register_request(ws_vendor_, "toggle_pause", ws_toggle_pause, this);
	obs_websocket_vendor_register_request(ws_vendor_, "add_chapter", ws_add_chapter, this);
	obs_websocket_vendor_register_request(ws_vendor_, "get_settings", ws_get_settings, this);
	obs_websocket_vendor_register_request(ws_vendor_, "configure", ws_configure, this);
	obs_websocket_vendor_register_request(ws_vendor_, "start_stream", ws_start_stream, this);
	obs_websocket_vendor_register_request(ws_vendor_, "stop_stream", ws_stop_stream, this);
	obs_websocket_vendor_register_request(ws_vendor_, "toggle_stream", ws_toggle_stream, this);
	obs_websocket_vendor_register_request(ws_vendor_, "save_replay", ws_save_replay, this);
	obs_websocket_vendor_register_request(ws_vendor_, "start_replay", ws_start_replay, this);
	obs_websocket_vendor_register_request(ws_vendor_, "stop_replay", ws_stop_replay, this);
	obs_websocket_vendor_register_request(ws_vendor_, "vertical_add_source", ws_vertical_add_source, this);
	obs_websocket_vendor_register_request(ws_vendor_, "vertical_status", ws_vertical_status, this);
	obs_websocket_vendor_register_request(ws_vendor_, "vertical_set_item", ws_vertical_set_item, this);
	obs_websocket_vendor_register_request(ws_vendor_, "vertical_select", ws_vertical_select, this);
	obs_websocket_vendor_register_request(ws_vendor_, "vertical_fit", ws_vertical_fit, this);
	obs_websocket_vendor_register_request(ws_vendor_, "vertical_set_layout", ws_vertical_set_layout, this);
	obs_websocket_vendor_register_request(ws_vendor_, "source_record_status", ws_source_record_status, this);
	obs_websocket_vendor_register_request(ws_vendor_, "start_source_record", ws_start_source_record, this);
	obs_websocket_vendor_register_request(ws_vendor_, "stop_source_record", ws_stop_source_record, this);
	obs_websocket_vendor_register_request(ws_vendor_, "toggle_source_record", ws_toggle_source_record, this);
	obs_log(LOG_INFO, "registered obs-websocket vendor obs-multi-source-record");
}
