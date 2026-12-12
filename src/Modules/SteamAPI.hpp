#pragma once

#include "Module.hpp"
#include "Utils.hpp"

class SteamAPI : public Module {
private:
	uint64_t (*GetSteamID)(ISteamUser *) = nullptr;

public:
	ISteamTimeline *g_timeline = nullptr;

	ISteamUser *(*SteamUser)() = nullptr;
	uint64_t GetLocalSteamID();

public:
	bool Init() override;
	void Shutdown() override;
	const char *Name() override {	
#ifdef _WIN32
		return MODULE("steam_api");
#else
		return MODULE("libsteam_api");
#endif
	}
};

extern SteamAPI *steam;
