#include "Features/Tas/Determinism/Internal.hpp"

#include "Event.hpp"
#include "Features/Tas/TasPlayer.hpp"
#include "Hook.hpp"
#include "Interface.hpp"
#include "Modules/Console.hpp"
#include "Modules/SteamAPI.hpp"
#include "Offsets.hpp"
#include "Utils.hpp"
#include "Utils/Memory.hpp"
#include "Utils/SDK/KeyValues.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

using namespace TasDeterminism;
using Clock = std::chrono::steady_clock;

// Steam's answers arrive at any moment, and some of them change the game:
// - the profile events make the engine exec config.cfg again, which draws a random number;
// - the auth ticket answer, a game-server callback, zeroes the player's bounds until the next command.
// So a TAS waits for the profile before it starts, and from its reset load until it ends these answers are held back.
static bool holdSteam() {
	return PlayingTas() && ResetLoadRequested();
}

static bool isStartNow(const TasPlaybackInfo &info) {
	return info.GetMainHeader().startInfo.type == TasScriptStartType::StartImmediately;
}


// Profile and workshop events

struct HeldEvent {
	void *subscription;
	KeyValues *kv;
};

static Interface *g_matchEvents;
static std::vector<std::string> g_warmupEvents;  // the events let through since the TAS was activated
static std::vector<HeldEvent> g_heldEvents;
static bool g_profileLoaded;
static Clock::time_point g_lastSteamEvent;

// The warm-up loads let each event through once. Repeats are held, like everything after the warm-up.
static bool holdEvent(const char *name) {
	if (!PlayingTas() || isStartNow(tasPlayer->playbackInfo)) return false;
	bool repeat = std::find(g_warmupEvents.begin(), g_warmupEvents.end(), name) != g_warmupEvents.end();
	if (holdSteam() || repeat) return true;
	g_warmupEvents.push_back(name);
	return false;
}

DECL_DETOUR_T(void, BroadcastEvent, KeyValues *kv) {
	const char *name = kv ? kv->GetName() : "";
	bool isProfile = !strcmp(name, "OnProfileDataLoaded");
	bool isWorkshop = !strcmp(name, "CommunityMapListener_Added");

	if (isProfile || isWorkshop) {
		if (holdEvent(name)) {
			g_heldEvents.push_back({thisptr, kv});
			return;
		}
		if (isProfile) g_profileLoaded = true;
		g_lastSteamEvent = Clock::now();
	}
	BroadcastEvent(thisptr, kv);
}

void TasDeterminism::ForgetWarmupEvents() {
	g_warmupEvents.clear();
}

static void deliverHeldEvents() {
	auto held = std::move(g_heldEvents);
	g_heldEvents.clear();
	for (auto &event : held) BroadcastEvent(event.subscription, event.kv);
}

ON_INIT {
	if (!Supported()) return;
	auto framework = Interface::Get(MODULE("matchmaking"), "MATCHFRAMEWORK_001");
	auto events = framework ? Memory::VMT<void *(__rescall *)(void *)>(framework, Offsets::GetEventsSubscription)(framework) : nullptr;
	g_matchEvents = Interface::Create(events);
	if (!g_matchEvents) return ReportMissing("matchmaking events");
	g_matchEvents->Hook(BroadcastEvent_Hook, BroadcastEvent, Offsets::BroadcastEvent);
}

void TasDeterminism::UnhookSteam() {
	Interface::Delete(g_matchEvents);
	g_matchEvents = nullptr;
	deliverHeldEvents();  // after unhooking, so that nothing these events trigger is held again
}


// Game-server callbacks. The engine runs them every 0.1 s of real time. While they are not run, Steam keeps them queued.
//
// Before coop scripts are supported: a denied auth ticket is ignored in single player, but in coop it would disconnect a
// partner who is not on the LAN once the TAS ends.

static void (*SteamGameServer_RunCallbacks)();
static void SteamGameServer_RunCallbacks_Detour();
static Hook g_SteamGameServer_RunCallbacks_Hook(&SteamGameServer_RunCallbacks_Detour);
static void SteamGameServer_RunCallbacks_Detour() {
	if (holdSteam()) return;
	g_SteamGameServer_RunCallbacks_Hook.Disable();
	SteamGameServer_RunCallbacks();
	g_SteamGameServer_RunCallbacks_Hook.Enable();
}

ON_INIT {
	if (!Supported()) return;
	SteamGameServer_RunCallbacks = Memory::GetSymbolAddress<void (*)()>(Memory::GetModuleHandleByName(steam->Name()), "SteamGameServer_RunCallbacks");
	if (!SteamGameServer_RunCallbacks) return ReportMissing("SteamGameServer_RunCallbacks");
	g_SteamGameServer_RunCallbacks_Hook.SetFunc(SteamGameServer_RunCallbacks);
}


// Waiting for the profile, like a player who waits at the menu after launching the game. The profile counts as loaded
// once its first event has arrived and no other event has followed for PROFILE_QUIET_SECS.

static constexpr double PROFILE_QUIET_SECS = 1.5;
static constexpr double PROFILE_WAIT_SECS = 10;

static bool g_waiting;
static bool g_waitTimedOut;  // later TASes do not wait again
static Clock::time_point g_waitStart;

static double secondsSince(Clock::time_point t) {
	return std::chrono::duration<double>(Clock::now() - t).count();
}

static bool profileLoaded() {
	return g_profileLoaded && secondsSince(g_lastSteamEvent) >= PROFILE_QUIET_SECS;
}

bool TasDeterminism::WaitForProfile(const TasPlaybackInfo &info) {
	if (!Enabled() || g_waitTimedOut || profileLoaded() || isStartNow(info)) return false;

	// The player already gets the script, so that sar_tas_replay, the TAS protocol and sar_tas_stop see it
	tasPlayer->playbackInfo = info;
	g_waiting = true;
	g_waitStart = Clock::now();
	console->Print("sar_rng_fix: waiting for Steam's profile data (at most %g s)\n", PROFILE_WAIT_SECS);
	return true;
}

bool TasDeterminism::WaitingForProfile() {
	return g_waiting;
}

void TasDeterminism::CancelProfileWait() {
	g_waiting = false;
}

static void profileWaitFrame() {
	if (!g_waiting) return;
	if (Enabled() && !profileLoaded()) {  // setting the cvar to 0 ends the wait
		if (secondsSince(g_waitStart) < PROFILE_WAIT_SECS) return;
		console->Warning("sar_rng_fix: Steam's profile data did not load in %g s; starting the TAS\n", PROFILE_WAIT_SECS);
		g_waitTimedOut = true;
	}
	g_waiting = false;
	tasPlayer->Activate(tasPlayer->playbackInfo);
}

void TasDeterminism::SteamFrame() {
	profileWaitFrame();
	if (!PlayingTas()) deliverHeldEvents();
}
