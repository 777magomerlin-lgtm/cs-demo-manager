#include "playback_sync.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

#include "clock.h"
#include "log.h"
#include "playback_overlay.h"
#include "playback_overlay_state.h"
#include "player_controllers.h"
#include "plugin.h"
#include "websocket.h"

using nlohmann::json;

// The state is sent only for that long after the last message of the app, which sends one regularly while its viewer
// is synced. Nothing has to be turned off when the viewer is closed.
constexpr long long syncLeaseMilliseconds = 6000;
constexpr long long stateIntervalMilliseconds = 100;
// A seek close to the current tick counts as landed before the demo moved, the state is held for that long.
constexpr long long seekHoldMilliseconds = 300;
constexpr long long pauseRetryMilliseconds = 300;
constexpr int maxPauseAttempts = 5;

struct SyncRequest {
    int tick = -1;
    int isPaused = -1;  // -1 when not asked for.
    float speed = 0.f;
    uint64_t steamId = 0;
};

static std::mutex requestMutex;
static SyncRequest pendingRequest;
static std::atomic<long long> lastMessageMilliseconds{-1};

// Only touched on the game thread.
static int wantedPause = -1;
static int pauseAttempts = 0;
static long long lastPauseMilliseconds = 0;
static long long lastSeekMilliseconds = -seekHoldMilliseconds;
static long long lastStateMilliseconds = 0;

void HandlePlaybackSyncMessage(const json& payload) {
    SyncRequest request;
    if (payload.is_object()) {
        if (payload.contains("tick") && payload["tick"].is_number()) {
            request.tick = payload["tick"].get<int>();
        }
        if (payload.contains("isPaused") && payload["isPaused"].is_boolean()) {
            request.isPaused = payload["isPaused"].get<bool>() ? 1 : 0;
        }
        if (payload.contains("speed") && payload["speed"].is_number()) {
            request.speed = payload["speed"].get<float>();
        }
        if (payload.contains("steamId") && payload["steamId"].is_string()) {
            request.steamId = strtoull(payload["steamId"].get<std::string>().c_str(), NULL, 10);
        }
    }

    // Several messages can arrive within a frame, the last value of each field wins.
    std::lock_guard<std::mutex> lock(requestMutex);
    if (request.tick >= 0) {
        pendingRequest.tick = request.tick;
    }
    if (request.isPaused >= 0) {
        pendingRequest.isPaused = request.isPaused;
    }
    if (request.speed > 0.f) {
        pendingRequest.speed = request.speed;
    }
    if (request.steamId != 0) {
        pendingRequest.steamId = request.steamId;
    }
    lastMessageMilliseconds = NowMilliseconds();
}

static void SpectateSteamId(uint64_t steamId) {
    if (steamId == spectatedSteamId) {
        return;
    }

    PlayerController controllers[maxPlayerSlots];
    int controllerCount = ListPlayerControllers(controllers, maxPlayerSlots);
    const PlayerController* controller = FindControllerBySteamId(controllers, controllerCount, steamId);
    if (controller == NULL) {
        Log("Sync: player with SteamID %llu not found", (unsigned long long)steamId);
        return;
    }

    int slot = controller->entityIndex - 1;
    NotePlaybackPlayerPicked(slot);
    SpectatePlaybackPlayer(slot);
}

static void ApplyRequest(const SyncRequest& request, long long now) {
    if (request.speed > 0.f) {
        char command[64];
        snprintf(command, sizeof(command), "demo_timescale %g", request.speed);
        QueueEngineCommand(command);
    }

    if (request.tick >= 0) {
        // The game may move the camera to another player during a seek, unless the camera lock takes care of it.
        uint64_t followSteamId = request.steamId;
        if (followSteamId == 0 && lockedSteamId == 0) {
            followSteamId = spectatedSteamId;
        }
        QueueSeek(request.tick, followSteamId);
        lastSeekMilliseconds = now;
    } else if (request.steamId != 0) {
        SpectateSteamId(request.steamId);
    }

    if (request.isPaused >= 0) {
        wantedPause = request.isPaused;
        pauseAttempts = 0;
        lastPauseMilliseconds = now - pauseRetryMilliseconds;
    }
}

// Once a seek has landed: a pause sent before could be undone by it.
static void ApplyWantedPause(bool isPaused, long long now) {
    if (wantedPause < 0) {
        return;
    }

    if (isPaused == (wantedPause == 1) || pauseAttempts >= maxPauseAttempts) {
        wantedPause = -1;
        return;
    }

    if (now - lastPauseMilliseconds >= pauseRetryMilliseconds) {
        lastPauseMilliseconds = now;
        pauseAttempts++;
        QueueEngineCommand(wantedPause == 1 ? "demo_pause" : "demo_resume");
    }
}

static void SendPlaybackState(const PlaybackState& state, bool isSeeking) {
    json payload;
    payload["tick"] = state.tick;
    payload["isPaused"] = state.isPaused;
    payload["speed"] = state.speed;
    payload["isSeeking"] = isSeeking;
    uint64_t steamId = spectatedSteamId;
    payload["steamId"] = steamId == 0 ? json(nullptr) : json(std::to_string(steamId));
    {
        std::lock_guard<std::mutex> lock(demoPathMutex);
        payload["demoPath"] = playbackDemoPath;
        payload["checksum"] = playbackDemoChecksum.empty() ? json(nullptr) : json(playbackDemoChecksum);
    }

    json message;
    message["name"] = "playback-state";
    message["payload"] = payload;
    SendMsg(message);
}

void UpdatePlaybackSync(const PlaybackState& state) {
    long long lastMessage = lastMessageMilliseconds;
    if (lastMessage < 0) {
        return;
    }

    long long now = NowMilliseconds();
    SyncRequest request;
    {
        std::lock_guard<std::mutex> lock(requestMutex);
        request = pendingRequest;
        pendingRequest = SyncRequest();
    }
    ApplyRequest(request, now);

    bool isSeeking = IsPlaybackSeekPending() || now - lastSeekMilliseconds < seekHoldMilliseconds;
    if (!isSeeking) {
        ApplyWantedPause(state.isPaused, now);
    }

    if (now - lastMessage > syncLeaseMilliseconds || now - lastStateMilliseconds < stateIntervalMilliseconds) {
        return;
    }

    lastStateMilliseconds = now;
    SendPlaybackState(state, isSeeking || wantedPause >= 0);
}

void ResetPlaybackSync() {
    std::lock_guard<std::mutex> lock(requestMutex);
    pendingRequest = SyncRequest();
    wantedPause = -1;
}
