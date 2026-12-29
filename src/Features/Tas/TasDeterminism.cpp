#include "Features/Tas/Determinism/Internal.hpp"

#include "Cheats.hpp"
#include "Event.hpp"
#include "Features/Session.hpp"
#include "Features/Tas/TasPlayer.hpp"
#include "Modules/Console.hpp"
#include "Modules/Engine.hpp"
#include "Modules/EngineDemoRecorder.hpp"
#include "Modules/Server.hpp"
#include "Offsets.hpp"
#include "SAR.hpp"
#include "Utils.hpp"
#include "Variable.hpp"

#include <string>

static std::string g_missing;  // what the ON_INITs did not find
static bool g_tasOn;           // the current TAS was started with the cvar on, and it has not been turned off since

DECL_CVAR_CALLBACK(sar_rng_fix);
Variable sar_rng_fix("sar_rng_fix", "0", 0, 1, "Deterministic TAS playback: every TAS plays like the first playback after launching the game, with SAR's fast loads (see docs/determinism.md).\n", FCVAR_NONE, sar_rng_fix_callback);
DECL_CVAR_CALLBACK(sar_rng_fix) {
	if (!sar_rng_fix.GetBool()) {
		g_tasOn = false;  // for the rest of this TAS, also if the cvar is set to 1 again
		TasDeterminism::ForgetHostTime();
		return;
	}
	if (!TasDeterminism::Supported()) {
		console->Print("sar_rng_fix is only supported in the Windows version of Portal 2 (also under Proton).\n");
	} else if (!g_missing.empty()) {
		console->Print("sar_rng_fix is not available: %s not found.\n", g_missing.c_str());
	} else {
		return;
	}
	sar_rng_fix.SetValue(0);
}

bool TasDeterminism::Supported() {
#ifndef _WIN32
	return false;  // the recorded values and the signatures are those of the Windows game
#else
	if (!sar.game->Is(SourceGame_Portal2) || !engine->GetGameDirectory) return false;
	std::string dir = engine->GetGameDirectory();
	return Utils::EndsWith(dir, "\\portal2") || Utils::EndsWith(dir, "/portal2");  // not a mod
#endif
}

void TasDeterminism::ReportMissing(const char *what) {
	console->DevWarning("sar_rng_fix: %s not found\n", what);
	g_missing += g_missing.empty() ? what : std::string(", ") + what;
}

bool TasDeterminism::Enabled() {
	return sar_rng_fix.GetBool();
}

void TasDeterminism::Unhook() {
	UnhookStartState();
	UnhookClocks();
	UnhookSound();
	UnhookSteam();
	UnhookIntelRecip();
}

// The start sequence of a map, cm or save script. A `start now` script has none: it stays in Warmup.
enum class StartStep {
	Warmup,      // until the reset load is requested
	Reset,       // from then until the first prerun restart is requested, or the reset session ends
	AfterReset,  // from then on: prerun restarts, and the map transition a `start next` script waits for
};

static StartStep g_step;
static int g_prerunDone;           // prerun restarts requested so far
static int g_reloadWaitLeft = -1;  // ticks until the next load is requested, -1: none is waiting
static int g_processSessions;      // sessions started since SAR was loaded
static bool g_inResetSession;
static int g_sessionStartTick;

bool TasDeterminism::PlayingTas() {
	return Enabled() && g_tasOn && tasPlayer->IsActive();
}

bool TasDeterminism::InStartSequence() {
	return PlayingTas() && !tasPlayer->IsReady();
}

bool TasDeterminism::ResetLoadPending() {
	return InStartSequence() && g_step == StartStep::Reset;
}

bool TasDeterminism::LoadAfterResetPending() {
	return InStartSequence() && g_step == StartStep::AfterReset;
}

bool TasDeterminism::ResetLoadRequested() {
	return g_step != StartStep::Warmup;
}

bool TasDeterminism::InResetSession() {
	return g_inResetSession;
}

int TasDeterminism::SessionStartTick() {
	return g_sessionStartTick;
}

bool TasDeterminism::StartsFromSave() {
	return tasPlayer->playbackInfo.GetMainHeader().startInfo.type == TasScriptStartType::LoadQuicksave;
}

static bool canPlay(const TasPlaybackInfo &info) {
	if (!TasDeterminism::Enabled()) return true;
	auto h = info.GetMainHeader();
	if (h.rngManipFile != "") {
		console->Print("sar_rng_fix: rngmanip replays another session's random seeds. Remove the line or set sar_rng_fix 0.\n");
		return false;
	}
	bool nextNow = h.startInfo.isNext && h.startInfo.type == TasScriptStartType::StartImmediately;
	if (nextNow || info.IsCoop()) {
		console->Print("sar_rng_fix does not support %s scripts yet. Set sar_rng_fix 0 to play this one.\n", nextNow ? "'start next now'" : "coop");
		return false;
	}
	return true;
}

bool TasDeterminism::OnActivate(const TasPlaybackInfo &info) {
	if (!canPlay(info)) return false;
	if (WaitForProfile(info)) return false;
	g_tasOn = Enabled();
	g_step = StartStep::Warmup;
	g_prerunDone = 0;
	ForgetWarmupEvents();
	if (g_tasOn) ResetStuckTimers();
	if (g_tasOn && !(sar_loads_frametime.GetBool() && sar_loads_uncap.GetBool() && sar_loads_norender.GetBool())) {
		console->Print("sar_rng_fix: turning on fast loads (sar_fast_load_preset full changes your loading settings)\n");
		engine->ExecuteCommand("sar_fast_load_preset full");
	}
	return true;
}

void TasDeterminism::OnStop() {
	g_reloadWaitLeft = -1;
	CancelProfileWait();
}

// A fresh launch records no demo during its first load, so none is recorded during the start sequence
static void stopDemo() {
	auto *dr = engine->demorecorder;
	if (!dr || !dr->hasLoaded || !dr->m_bRecording) return;
	if (!dr->isRecordingDemo && !*dr->m_bRecording) return;
	if (dr->isRecordingDemo) dr->Stop();
	*dr->m_bRecording = false;
	dr->isRecordingDemo = false;
	console->Print("sar_rng_fix: demo recording stopped during the loads before the TAS; use sar_record_at to record the TAS.\n");
}

// The reset load is a restart_level (a `load` for a save script). Exception: on sp_a5_credits a restart_level load is
// 2 ticks longer than the `map` load of a fresh launch, so that map is loaded with `map` again. So is the start map of a
// `start next` script, which is not the current map after its transition.
static void reload() {
	auto si = tasPlayer->playbackInfo.GetMainHeader().startInfo;
	if (TasDeterminism::StartsFromSave()) {
		engine->ExecuteCommand(Utils::ssprintf("load %s", si.param.c_str()).c_str());
	} else if (si.isNext || (g_step == StartStep::Reset && si.param == "sp_a5_credits")) {
		engine->ExecuteCommand("disconnect");
		engine->ExecuteCommand(Utils::ssprintf("map %s", si.param.c_str()).c_str());
	} else {
		engine->ExecuteCommand("restart_level");
	}
}

static void reloadAfter(int ticks) {
	if (ticks > 0) {
		g_reloadWaitLeft = ticks;
	} else {
		reload();
	}
}

ON_EVENT(POST_TICK) {
	if (g_reloadWaitLeft < 0 || !event.simulating || --g_reloadWaitLeft > 0) return;
	g_reloadWaitLeft = -1;
	reload();
}

// Requests the next prerun restart, now or after the script's prerun_wait. False: they are all done.
static bool prerunStep(const TasScriptHeader &h) {
	if (g_prerunDone >= h.prerunRestarts) return false;
	g_step = StartStep::AfterReset;
	++g_prerunDone;
	reloadAfter(h.prerunWait);
	return true;
}

// The second load of a process can be 2 ticks longer than the others. So that it is never the reset load, the first TAS of
// a process gets a second warm-up load.
static constexpr int WARMUP_SESSIONS = 2;

// Loading a `start next` script's save again right after its map transition can crash the game
static constexpr int WARMUP_WAIT_AFTER_TRANSITION = 40;

static void checkLoadTicks() {
	int expected = tasPlayer->playbackInfo.GetMainHeader().expectLoadTicks;
	if (expected < 0 || g_sessionStartTick == expected) return;
	console->Warning("sar_rng_fix: the session started at tick %d, not expect_load_ticks %d: the TAS can play differently.\n", g_sessionStartTick, expected);
}

// Runs at the start of the session the script would start in. True: another load was requested first.
static bool startStep() {
	if (!TasDeterminism::InStartSequence() || tasPlayer->numSessionsBeforeStart != 1) return false;
	auto h = tasPlayer->playbackInfo.GetMainHeader();
	if (h.startInfo.type == TasScriptStartType::StartImmediately) return false;
	if (g_step == StartStep::Warmup) {
		if (g_processSessions >= WARMUP_SESSIONS) g_step = StartStep::Reset;
		reloadAfter(h.startInfo.isNext ? WARMUP_WAIT_AFTER_TRANSITION : 0);
		return true;
	}
	return prerunStep(h);
}

bool TasDeterminism::OnSessionStart() {
	g_inResetSession = ResetLoadPending();
	g_sessionStartTick = server->gpGlobals ? server->gpGlobals->tickcount : -1;
	StartStateSessionStart();
	ClocksSessionStart();
	++g_processSessions;
	if (g_inResetSession) checkLoadTicks();
	bool reloading = startStep();
	if (reloading && tasPlayer->playbackInfo.GetMainHeader().startInfo.isNext) {
		++tasPlayer->numSessionsBeforeStart;  // the map transition comes again
	}
	SoundSessionStart();
	return reloading;
}

ON_EVENT(SESSION_END) {
	// With sar_autorecord 0 or 1 a running demo would continue into the next load of the start sequence. With -1,
	// EngineDemoRecorder's own SESSION_END handler stops it.
	if (TasDeterminism::InStartSequence() && sar_autorecord.GetInt() != -1) stopDemo();
	if (g_inResetSession && g_step == StartStep::Reset) g_step = StartStep::AfterReset;
	TasDeterminism::SoundSessionEnd();
}

ON_EVENT_P(FRAME, 1) {
	TasDeterminism::SteamFrame();
	TasDeterminism::SoundLockstepFrame();
	TasDeterminism::IntelRecipFrame();
}

// CServerGameDLL::LevelInit, before the map's entities spawn
DECL_DETOUR_T(bool, ServerLevelInit, const char *map, const char *ents, const char *oldLevel, const char *landmark, bool loadGame, bool background) {
	using namespace TasDeterminism;
	if (InStartSequence()) {
		stopDemo();
		// ResetRandomState is last, so that nothing the other steps run can draw from the random stream after it is set.
		// A warm-up load only gets ResetSoundState and ResetView, a load after the reset session nothing.
		bool resetLoad = g_step == StartStep::Reset;
		if (resetLoad) FlushSoundSystems();
		if (resetLoad) ResetHostTime();
		if (g_step != StartStep::AfterReset) {
			ResetSoundState();
			ResetView();
		}
		if (resetLoad) ResetRandomState();
	}
	return ServerLevelInit(thisptr, map, ents, oldLevel, landmark, loadGame, background);
}

ON_INIT {
	if (!TasDeterminism::Supported()) return;
	if (!server->g_ServerGameDLL || !server->g_ServerGameDLL->Hook(ServerLevelInit_Hook, ServerLevelInit, Offsets::LevelInit)) TasDeterminism::ReportMissing("LevelInit");
}
