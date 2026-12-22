#pragma once

#include <nlohmann/json.hpp>

struct PlaybackState;

// Keeps the 2D viewer of the app and the demo playback in sync: the app sends what the user does in the viewer, the
// plugin sends the state of the playback.

// Handles a "sync-playback" message. Safe to call from the WebSocket thread, the work is done by UpdatePlaybackSync.
void HandlePlaybackSyncMessage(const nlohmann::json& payload);
// Applies what the app asked for and sends the state. Called every frame on the game thread while a demo is playing.
void UpdatePlaybackSync(const PlaybackState& state);
void ResetPlaybackSync();
