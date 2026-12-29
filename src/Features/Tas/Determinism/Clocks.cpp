#include "Features/Tas/Determinism/Internal.hpp"

#include "Event.hpp"
#include "Features/Renderer.hpp"
#include "Hook.hpp"
#include "Modules/Console.hpp"
#include "Modules/Engine.hpp"
#include "Offsets.hpp"
#include "Utils.hpp"
#include "Utils/Memory.hpp"
#include "Variable.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

using namespace TasDeterminism;

// Every clock here advances by exactly 1/host_framerate per frame (lockstep) instead of following real time. The TAS
// player sets host_framerate while a TAS is active. While it is 0, the clocks follow real time.
static float lockstepDt() {
	return host_framerate.GetFloat() > 0 ? 1.0f / host_framerate.GetFloat() : 0.0f;
}


// The engine's realtime

float TasDeterminism::FrameTime(float dt) {
	float lockstep = lockstepDt();
	return Enabled() && lockstep > 0 ? lockstep : dt;
}


// net_time, which decides when snapshots and usercmds are sent. It must not go back, so when lockstep ends ahead of real
// time (uncapped playback) it keeps that lead.

static double g_netTime = -1;  // < 0: following real time
static double g_netLead;

static void (*NET_SetTime)(double);
static void NET_SetTime_Detour(double t);
static Hook g_NET_SetTime_Hook(&NET_SetTime_Detour);
static void NET_SetTime_Detour(double t) {
	if (Enabled() && lockstepDt() > 0) {
		if (g_netTime < 0) g_netTime = t + g_netLead;
		t = g_netTime;
	} else {
		if (g_netTime >= 0) g_netLead = std::max(0.0, g_netTime - t);
		g_netTime = -1;
		t += g_netLead;
	}
	g_NET_SetTime_Hook.Disable();
	NET_SetTime(t);
	g_NET_SetTime_Hook.Enable();
}

ON_INIT {
	if (!Supported()) return;
	NET_SetTime = (void (*)(double))Memory::Scan(engine->Name(), Offsets::NET_SetTime);
	if (!NET_SetTime) return ReportMissing("NET_SetTime");
	g_NET_SetTime_Hook.SetFunc(NET_SetTime);
}


// The sound mixer normally mixes as much audio as the sound device has played. In the engine's movie mode it mixes one
// frame of audio per frame. This runs every frame because the end of a sar_render turns movie mode off.
void TasDeterminism::SoundLockstepFrame() {
	Renderer::SetLockstepSound(Enabled());
}


// The sound clock. Each frame the mixer paints samples up to soundtime + the mix-ahead time, rounded down to a multiple of
// 4. What earlier frames left in it is removed at each session start of the start sequence.

static constexpr double SOUND_RATE = 44100.0;

static long long *g_soundtime;
static long long *g_paintedtime;
static double *g_soundtimeFrac;
static float *g_mixaheadFilter;
static float *g_lastMixHostTime;
static Variable snd_mixahead;

static void soundClockStart() {
	long long soundtime = *g_soundtime;
	*g_soundtime = soundtime - ((soundtime % 4) + 4) % 4;
	*g_soundtimeFrac = 0.0;

	// In movie mode the engine does not mix twice at the same host time. ResetHostTime sets the host time back, sometimes
	// to exactly the last one it mixed at.
	*g_lastMixHostTime = -1.0f;

	// The engine smooths the frame time with this filter. Run it until it settles, which is not exactly at dt.
	float dt = lockstepDt();
	if (dt > 0) {
		float filter = dt;
		for (int i = 0; i < 256; ++i) filter = 0.9f * filter + dt * 0.1f;
		*g_mixaheadFilter = filter;
	}

	// If the mixer has already painted past the end of this frame, move the clock forward so that it paints again from the
	// next frame on
	double ahead = ((double)snd_mixahead.GetFloat() + (double)*g_mixaheadFilter) * SOUND_RATE;
	long long paintEnd = (*g_soundtime + (long long)ahead) & ~3LL;
	long long backlog = *g_paintedtime - paintEnd;
	if (backlog > 0) *g_soundtime += (backlog + 3) & ~3LL;
}

ON_INIT {
	if (!Supported()) return;
	auto getSoundTime = Memory::Scan(engine->Name(), Offsets::GetSoundTime_soundtimeSig);
	auto paintedtime = Memory::Scan(engine->Name(), Offsets::S_Update_Guts_paintedtimeSig, Offsets::S_Update_Guts_paintedtimeOff);
	auto mixaheadFilter = Memory::Scan(engine->Name(), Offsets::S_Update_mixaheadFilterSig, Offsets::S_Update_mixaheadFilterOff);
	snd_mixahead = Variable("snd_mixahead");
	if (!getSoundTime || !paintedtime || !mixaheadFilter || !snd_mixahead.ThisPtr()) return ReportMissing("the sound clock");

	g_soundtime = Memory::Deref<long long *>(getSoundTime + Offsets::GetSoundTime_soundtimeOff);
	g_soundtimeFrac = Memory::Deref<double *>(getSoundTime + Offsets::GetSoundTime_soundtimeFracOff);
	g_lastMixHostTime = Memory::Deref<float *>(getSoundTime + Offsets::GetSoundTime_lastHostTimeOff);
	g_paintedtime = Memory::Deref<long long *>(paintedtime);
	g_mixaheadFilter = Memory::Deref<float *>(mixaheadFilter);
}


// The two clocks below are read with a `call [import]` of a tier0 function. patchCall makes such an instruction call a
// function of this file instead.

static std::vector<Memory::Patch *> g_callPatches;

static void *callTarget(uintptr_t site) {
	auto code = (uint8_t *)site;
	bool isImportCall = code[0] == 0xFF && code[1] == 0x15;
	return isImportCall ? Memory::DerefDeref<void *>(site + 2) : nullptr;
}

static void patchCall(uintptr_t site, void *target) {
	unsigned char code[6] = {0xE8, 0, 0, 0, 0, 0x90};  // call target; nop
	int32_t offset = (int32_t)((uintptr_t)target - (site + 5));
	memcpy(code + 1, &offset, sizeof offset);

	auto patch = new Memory::Patch();
	patch->Execute(site, code, sizeof code);
	g_callPatches.push_back(patch);
}

void TasDeterminism::UnhookClocks() {
	for (auto patch : g_callPatches) delete patch;
	g_callPatches.clear();
}


// Plat_MSTime, as the DSP code sees it: presets expire and cross-fade on it. Like net_time it does not go back.

static unsigned (*g_realMSTime)();
static double g_dspSeconds = -1;  // since the clock was restarted, < 0: following real time
static unsigned g_dspRestartMS;   // what the clock read when it was restarted
static unsigned g_dspLead;        // how far it was ahead of real time when lockstep last ended

static unsigned LockstepMSTime() {
	if (g_dspSeconds < 0) return g_realMSTime() + g_dspLead;
	return g_dspRestartMS + (unsigned)(g_dspSeconds * 1000.0 + 0.5);
}

static void dspClockRestart() {
	g_dspRestartMS = LockstepMSTime();
	g_dspSeconds = 0;
}

static void dspClockFrame(float dt) {
	if (Enabled() && dt > 0) {
		if (g_dspSeconds < 0) {
			dspClockRestart();
		} else {
			g_dspSeconds += dt;
		}
	} else if (g_dspSeconds >= 0) {
		unsigned lockstep = LockstepMSTime();
		unsigned real = g_realMSTime();
		g_dspLead = lockstep > real ? lockstep - real : 0;
		g_dspSeconds = -1;
	}
}

ON_INIT {
	if (!Supported()) return;
	g_realMSTime = Memory::GetSymbolAddress<unsigned (*)()>(Memory::GetModuleHandleByName(console->Name()), "Plat_MSTime");
	auto first = Memory::Scan(engine->Name(), Offsets::DSP_firstMSTimeCallSig, Offsets::DSP_firstMSTimeCallOff);
	auto last = Memory::Scan(engine->Name(), Offsets::DSP_lastMSTimeCallSig, Offsets::DSP_lastMSTimeCallOff);

	// All calls between these two belong to the DSP code. If they are far apart, a signature matched something else.
	std::vector<uintptr_t> calls;
	if (g_realMSTime && first && last && last - first < 0x10000) {
		for (auto addr = first; addr <= last; ++addr) {
			if (callTarget(addr) == (void *)g_realMSTime) calls.push_back(addr);
		}
	}
	if (calls.empty()) return ReportMissing("the DSP clock");
	for (auto call : calls) patchCall(call, (void *)&LockstepMSTime);
}


// Plat_FloatTime, as the sound operator math_random sees it: it seeds its random numbers with this time * 100

static constexpr double SOUND_RANDOM_START_TIME = 8.505307;  // recorded at the first tick of a first playback

static double (*g_realFloatTime)();
static double g_soundRandomSeconds = -1;  // since the clock was last restarted, < 0: never

static double LockstepSoundRandomTime() {
	if (g_soundRandomSeconds < 0 || !Enabled() || lockstepDt() <= 0) return g_realFloatTime();
	return SOUND_RANDOM_START_TIME + g_soundRandomSeconds;
}

ON_INIT {
	if (!Supported()) return;
	g_realFloatTime = Memory::GetSymbolAddress<double (*)()>(Memory::GetModuleHandleByName(console->Name()), "Plat_FloatTime");
	auto call = Memory::Scan(engine->Name(), Offsets::CSosOperatorRandom_Execute_FloatTime, Offsets::CSosOperatorRandom_Execute_FloatTimeOff);
	if (!g_realFloatTime || !call || callTarget(call) != (void *)g_realFloatTime) return ReportMissing("CSosOperatorRandom::Execute's clock");
	patchCall(call, (void *)&LockstepSoundRandomTime);
}


void TasDeterminism::ClocksSessionStart() {
	if (!InStartSequence() || LoadAfterResetPending()) return;
	soundClockStart();
	if (lockstepDt() > 0) dspClockRestart();
	g_soundRandomSeconds = 0;
}

void TasDeterminism::LockstepFrame() {
	float dt = lockstepDt();
	dspClockFrame(dt);
	if (dt <= 0) return;
	if (g_netTime >= 0) g_netTime += dt;
	if (g_soundRandomSeconds >= 0) g_soundRandomSeconds += dt;
}
