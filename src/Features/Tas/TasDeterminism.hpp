#pragma once

struct CUserCmd;
struct TasPlaybackInfo;

// sar_rng_fix: every TAS plays like the first playback after launching the game (docs/determinism.md).
// The cvar can only be 1 in the Windows version of Portal 2. While it is 0, the functions below change nothing in the game.
namespace TasDeterminism {
	bool Enabled();  // sar_rng_fix is 1
	void Unhook();   // restores the engine code and vtables patched at load

	// TasPlayer
	bool OnActivate(const TasPlaybackInfo &info);  // false: the script is refused, or is activated again later
	bool WaitingForProfile();                      // an activation is waiting for Steam's profile data
	void OnStop();
	bool OnSessionStart();   // true: another load runs before the script starts
	bool InStartSequence();  // a TAS started with the cvar on is active and has not reached its first tick

	// engine and server hooks
	void OnSignonState(int state);
	float FrameTime(float dt);   // the frame time realtime advances by
	void LockstepFrame();        // once per frame that advances realtime
	float HostTime(float real);  // the host time CheckStuck sees
	void UsercmdSeed(CUserCmd *cmd);
	void OnEntityRemoved(void *ent);
}  // namespace TasDeterminism
