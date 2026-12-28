// game_audio.hpp  --  Custom heard through the game's own sound engine.
//
// With the copied station's songs kept (silence_clone=0), the game plays real songs on Custom: in the
// car, from portable speakers, anywhere. The game decodes every song through the Xbox audio chip's
// interface (xapu.dll, emulated by the runner): XApuEnqueueCommand(PROCESS) turns one Opus packet into
// 20 ms of PCM in the game's buffer, and XApuDequeueResult hands the finished result back. Some runners
// (vodka, LARP_AUDIO_ASYNC) decode on their own threads after the enqueue returns, so this module
// fingerprints each packet at enqueue time and changes the decoded sound only when the game dequeues it,
// which works whether the runner decodes synchronously or not. A stream whose packets
// belong to the song Custom is playing right now (found by packet fingerprints, research index
// custom-index.lsix, and the song's length, which the game reports per station) gets your music written
// over the decoded sound, before the game places it in the world. Distance, direction, walls, rooms and the
// car's own sound then come from the game, exactly as for its stations.
#pragma once

#include "radio_engine.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace fm {

// Loads the fingerprint index and wraps the decoder import. False (and logs why) if it can't.
bool game_audio_install(LogFn log, const std::wstring& index_path);
void game_audio_uninstall();
bool game_audio_installed();

// The stations whose current song length is checked (Custom's song must not match any of them).
size_t game_audio_station_count();
uint32_t game_audio_station_hash(size_t i);
// Song lengths in seconds (0 = none), from AUDIO::_GET_CURRENT_TRACK_DURATION, every game tick.
void game_audio_set_lengths(float custom, const float* stations, size_t n);

// Your music, from the radio engine's worker: interleaved stereo at `rate`, already at its volume.
void game_feed_push(const int16_t* stereo, size_t frames, unsigned rate, float gain);
// Extra loudness for everything fed to the game (dB), with a soft limiter so peaks don't clip.
void game_feed_set_boost_db(float db);
// Song change / skip: streams drop what they have not played yet and go straight to the new audio.
void game_feed_flush();
// Custom is heard right now (your car on Custom, or a speaker near you): its DJ voice is silenced.
void game_audio_select_station(int station);
bool game_audio_load_broadcast(size_t station, const std::wstring& directory, const std::wstring& live);
void game_audio_prepare_wheel(size_t station);
void game_audio_start_live(bool car_only, const std::wstring& directory, LogFn log);
bool game_audio_is_live(size_t station);
const char* game_audio_station_name(size_t station);
std::string game_audio_display_name(size_t station);
uint64_t game_audio_world_packets(size_t station);
unsigned game_audio_track_count(size_t station);
uint64_t game_audio_broadcast_duration_ms(size_t station);
uint32_t game_audio_playing_track();
bool game_audio_station_insertion(size_t station);
uint32_t game_audio_world_track(size_t station, unsigned max_age_ms);
std::string game_audio_track_label(size_t station, uint32_t index, bool artist);
std::string game_audio_track_line(size_t station, bool player_vehicle, bool second_line);
unsigned game_audio_broadcast_position_ms(size_t station);
// True if a Custom stream got your music within the last `ms` milliseconds.
bool game_audio_custom_heard(unsigned ms);
// For the log: streams replaced and packets of Custom's song that went through unchanged.
void game_audio_report_recent_banks(LogFn log);
void game_audio_stats(long long* replaced, long long* missed);

} // namespace fm
