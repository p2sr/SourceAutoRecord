#include "SAR.hpp"

#include "Version.hpp"

#include <cstring>
#include <ctime>
#include <curl/curl.h>

#ifdef _WIN32
#	include <filesystem>
#endif

#include "Cheats.hpp"
#include "Checksum.hpp"
#include "Command.hpp"
#include "CrashHandler.hpp"
#include "Event.hpp"
#include "Features.hpp"
#include "Features/Stats/StatsCounter.hpp"
#include "Features/SeasonalASCII.hpp"
#include "Game.hpp"
#include "Hook.hpp"
#include "InstanceIdentifier.hpp"
#include "Interface.hpp"
#include "Modules.hpp"
#include "Variable.hpp"

SAR sar;
EXPOSE_SINGLE_INTERFACE_GLOBALVAR(SAR, IServerPluginCallbacks, INTERFACEVERSION_ISERVERPLUGINCALLBACKS, sar);

// The engine loads plugins from the addons folder before VGUI and the client
// are initialized. SAR then undoes its partial load and runs this command
// until the game is ready, at which point it loads itself again.
static ConCommand *g_deferredLoadCommand = nullptr;
static Engine::_Cbuf_AddText g_deferredCbufAddText = nullptr;
static CUtlVector<IConsoleDisplayFunc *> *g_deferredDisplayFuncs = nullptr;

static void sar_deferred_load_callback(const CCommand &args) {
	// The game console registers its display function in EngineVGui()->Init.
	// The next flush after that is in Host_ReadConfiguration, which happens
	// after ClientDLL_Init but before config.cfg and autoexec.cfg are executed.
	if (g_deferredDisplayFuncs->m_Size == 0) {
		// A tick delay runs this on the next flush instead of this one
		g_deferredCbufAddText(0, "sar_deferred_load\n", 1);
		return;
	}

	if (sar.Load(nullptr, nullptr)) {
		tier1->UnregisterConCommand(tier1->g_pCVar->ThisPtr(), g_deferredLoadCommand);
	}
}

static bool DeferLoad() {
	if (auto engineClient = Interface::Create(MODULE("engine"), "VEngineClient015", false)) {
		auto ClientCmd = engineClient->Original(Offsets::ClientCmd);
		Memory::Read<Engine::_Cbuf_AddText>(ClientCmd + Offsets::Cbuf_AddText, &g_deferredCbufAddText);
		Interface::Delete(engineClient);
	}

	if (g_deferredCbufAddText) {
		if (!g_deferredLoadCommand) {
			g_deferredLoadCommand = new ConCommand("sar_deferred_load", sar_deferred_load_callback, "", FCVAR_HIDDEN, nullptr);
			*(void **)g_deferredLoadCommand = tier1->ConCommand_VTable;  // stealing vtable from the game
		}
		tier1->RegisterConCommand(tier1->g_pCVar->ThisPtr(), g_deferredLoadCommand);
		g_deferredDisplayFuncs = tier1->m_DisplayFuncs;
		g_deferredCbufAddText(0, "sar_deferred_load\n", 0);
		console->DevMsg("SAR: Waiting for the game to initialize...\n");
	} else {
		console->Warning("SAR: Failed to load SourceAutoRecord!\n");
	}

	tier1->Shutdown();
	InstanceIdentifier::Free();
	curl_global_cleanup();
	SAFE_DELETE(sar.features)
	SAFE_DELETE(sar.cheats)
	SAFE_DELETE(sar.modules)
	SAFE_DELETE(sar.plugin)
	SAFE_DELETE(sar.game)
	SAFE_DELETE(tier1)
	SAFE_DELETE(console)
	CrashHandler::Cleanup();
	return g_deferredCbufAddText != nullptr;
}

bool SAR::Load(CreateInterfaceFn interfaceFactory, CreateInterfaceFn gameServerFactory) {
	console = new Console();
	if (!console->Init())
		return false;
	modules = new Modules();
	features = new Features();
	cheats = new Cheats();
	plugin = new Plugin();
	game = Game::CreateNew();

#ifdef _WIN32
	// The auto-updater can create this file on Windows; we should try
	// to delete it.
	try {
		if (std::filesystem::exists("sar.dll.old-auto")) {
			std::filesystem::remove("sar.dll.old-auto");
		}
		if (std::filesystem::exists("sar.pdb.old-auto")) {
			std::filesystem::remove("sar.pdb.old-auto");
		}
	} catch (...) {
	}
#endif

	if (this->game) {
		this->game->LoadOffsets();

		CrashHandler::Init();

		curl_global_init(CURL_GLOBAL_ALL);
		InstanceIdentifier::Claim();

		tier1 = new Tier1();
		if (tier1->Init()) {
			if (tier1->m_DisplayFuncs->m_Size == 0) {
				return DeferLoad();
			}

			this->features->AddFeature<Cvars>(&cvars);
			this->features->AddFeature<Session>(&session);
			this->features->AddFeature<StepCounter>(&stepCounter);
			this->features->AddFeature<Summary>(&summary);
			this->features->AddFeature<Teleporter>(&teleporter);
			this->features->AddFeature<Stats>(&stats);
			this->features->AddFeature<StatsCounter>(&statsCounter);
			this->features->AddFeature<Sync>(&synchro);
			this->features->AddFeature<ReloadedFix>(&reloadedFix);
			this->features->AddFeature<Timer>(&timer);
			this->features->AddFeature<EntityInspector>(&inspector);
			this->features->AddFeature<SeamshotFind>(&seamshotFind);
			this->features->AddFeature<ClassDumper>(&classDumper);
			this->features->AddFeature<EntityList>(&entityList);
			this->features->AddFeature<TasController>(&tasControllers[0]);
			this->features->AddFeature<TasController>(&tasControllers[1]);
			this->features->AddFeature<TasPlayer>(&tasPlayer);
			this->features->AddFeature<PauseTimer>(&pauseTimer);
			this->features->AddFeature<DataMapDumper>(&dataMapDumper);
			this->features->AddFeature<FovChanger>(&fovChanger);
			this->features->AddFeature<Camera>(&camera);
			this->features->AddFeature<GroundFramesCounter>(&groundFramesCounter);
			this->features->AddFeature<TimescaleDetect>(&timescaleDetect);
			this->features->AddFeature<PlayerTrace>(&playerTrace);
			this->features->AddFeature<Timeline>(&timeline);

			this->modules->AddModule<InputSystem>(&inputSystem);
			this->modules->AddModule<Scheme>(&scheme);
			this->modules->AddModule<Surface>(&surface);
			this->modules->AddModule<VGui>(&vgui);
			this->modules->AddModule<Engine>(&engine);
			this->modules->AddModule<Client>(&client);
			this->modules->AddModule<Server>(&server);
			this->modules->AddModule<MaterialSystem>(&materialSystem);
			this->modules->AddModule<FileSystem>(&fileSystem);
			this->modules->AddModule<Matchmaking>(&matchmaking);
			this->modules->AddModule<SteamAPI>(&steam);
			this->modules->AddModule<VPhysics>(&vphysics);
			this->modules->AddModule<VScript>(&vscript);
			this->modules->InitAll();

			SarInitHandler::RunAll();

			if (engine && engine->hasLoaded) {
				engine->demoplayer->Init();
				engine->demorecorder->Init();

				this->cheats->Init();

				this->features->AddFeature<Listener>(&listener);

				if (this->game->Is(SourceGame_Portal2 | SourceGame_ApertureTag)) {
					this->features->AddFeature<WorkshopList>(&workshop);
				}

				if (this->game->Is(SourceGame_PortalStoriesMel)) {
					this->features->AddFeature<ChapterMenu>(&chapterMenu);
					this->features->AddFeature<ChallengeMode>(&cm);

					cm->LoadNodes(this->game->GetVersion());
					chapterMenu->LoadMaps(this->game->GetVersion());
				}
				
				AutoSubmit::LoadApiKey(false);

				if (listener) {
					listener->Init();
				}

				this->SearchPlugin();

				console->PrintActive("Loaded SourceAutoRecord, Version %s\n", SAR_VERSION);

				SeasonalASCII::Init();

				return true;
			} else {
				console->Warning("SAR: Failed to load engine module!\n");
			}
		} else {
			console->Warning("SAR: Failed to load tier1 module!\n");
		}
	} else {
		console->Warning("SAR: Game not supported!\n");
	}

	console->Warning("SAR: Failed to load SourceAutoRecord!\n");

	if (sar.cheats) {
		sar.cheats->Shutdown();
	}
	if (sar.features) {
		sar.features->DeleteAll();
	}

	if (sar.modules) {
		sar.modules->ShutdownAll();
	}

	// This isn't in sar.modules
	if (tier1) {
		tier1->Shutdown();
	}

	Variable::ClearAllCallbacks();
	SAFE_DELETE(sar.features)
	SAFE_DELETE(sar.cheats)
	SAFE_DELETE(sar.modules)
	SAFE_DELETE(sar.plugin)
	SAFE_DELETE(sar.game)
	SAFE_DELETE(tier1)
	SAFE_DELETE(console)
	CrashHandler::Cleanup();
	return false;
}

// SAR has to disable itself in the plugin list or the game might crash because of missing callbacks
// This is a race condition though
bool SAR::GetPlugin() {
	if (!engine) return false;
	auto s_ServerPlugin = reinterpret_cast<uintptr_t>(engine->s_ServerPlugin->ThisPtr());
	auto m_Size = *reinterpret_cast<int *>(s_ServerPlugin + CServerPlugin_m_Size);
	if (m_Size > 0) {
		auto m_Plugins = *reinterpret_cast<uintptr_t *>(s_ServerPlugin + CServerPlugin_m_Plugins);
		for (auto i = 0; i < m_Size; ++i) {
			auto ptr = *reinterpret_cast<CPlugin **>(m_Plugins + sizeof(uintptr_t) * i);
			if (!std::strcmp(ptr->m_szName, SAR_PLUGIN_SIGNATURE)) {
				this->plugin->ptr = ptr;
				this->plugin->index = i;
				return true;
			}
		}
	}
	return false;
}
void SAR::SearchPlugin() {
	this->findPluginThread = std::thread([this]() {
		GO_THE_FUCK_TO_SLEEP(1000);
		if (this->GetPlugin()) {
			this->plugin->ptr->m_bDisable = true;
		} else {
			console->DevWarning("SAR: Failed to find SAR in the plugin list!\nTry again with \"plugin_load\".\n");
		}
	});
	this->findPluginThread.detach();
}

void SAR::Unload() {
	if (unloading) return;
	unloading = true;

	curl_global_cleanup();
	if (statsCounter) {
		statsCounter->RecordData(session->GetTick());
		statsCounter->ExportToFile(sar_statcounter_filePath.GetString());
	}

	networkManager.Disconnect();

	Variable::ClearAllCallbacks();

	Hook::DisableAll();

	if (sar.cheats) {
		sar.cheats->Shutdown();
	}
	if (sar.features) {
		sar.features->DeleteAll();
	}

	if (sar.GetPlugin()) {
		// SAR has to unhook CEngine some ticks before unloading the module
		auto unload = std::string("plugin_unload ") + std::to_string(sar.plugin->index);
		engine->SendToCommandBuffer(unload.c_str(), SAFE_UNLOAD_TICK_DELAY);
	}

	if (sar.modules) {
		sar.modules->ShutdownAll();
	}

	// This isn't in sar.modules
	if (tier1) {
		tier1->Shutdown();
	}

	InstanceIdentifier::Free();

	SAFE_DELETE(sar.features)
	SAFE_DELETE(sar.cheats)
	SAFE_DELETE(sar.modules)
	SAFE_DELETE(sar.plugin)
	SAFE_DELETE(sar.game)

	if (console) {
		console->Print("Cya :)\n");
	}

	SAFE_DELETE(tier1)
	SAFE_DELETE(console)
	CrashHandler::Cleanup();
}

CON_COMMAND(sar_session, "sar_session - prints the current tick of the server since it has loaded\n") {
	auto tick = session->GetTick();
	console->Print("Session Tick: %i (%.3f)\n", tick, engine->ToTime(tick));
	if (*engine->demorecorder->m_bRecording) {
		tick = engine->demorecorder->GetTick();
		console->Print("Demo Recorder Tick: %i (%.3f)\n", tick, engine->ToTime(tick));
	}
	if (engine->demoplayer->IsPlaying()) {
		tick = engine->demoplayer->GetTick();
		console->Print("Demo Player Tick: %i (%.3f)\n", tick, engine->ToTime(tick));
	}
}
CON_COMMAND(sar_about, "sar_about - prints info about SAR plugin\n") {
	console->Print("SourceAutoRecord is a speedrun plugin for Source Engine games.\n");
	console->Print("More information at: https://github.com/p2sr/SourceAutoRecord or https://wiki.portal2.sr/SAR\n");
	console->Print("Game: %s\n", sar.game->Version());
	console->Print("Version: " SAR_VERSION "\n");
	console->Print("Built: " SAR_BUILT "\n");
}
CON_COMMAND(sar_cvars_dump, "sar_cvars_dump [all|game|sar] - dumps all cvars to a file\n") {
	auto filter = 1;
	if (args.ArgC() == 2) {
		if (!strcmp(args[1], "all")) filter = 0;
		else if (!strcmp(args[1], "game")) filter = 1;
		else if (!strcmp(args[1], "sar")) filter = 2;
		else console->Print("Invalid argument!\n");
	}
	std::string path = "cvars_";
	if (filter == 0) path += "all";
	if (filter == 1) path += "game";
	if (filter == 2) path += "sar";
	path += ".json";
	auto filepath = fileSystem->FindFileSomewhere(path).value_or(path);
	std::ofstream file(filepath);
	if (!file.is_open()) {
		console->Print("Failed to open file!\n");
		return;
	}
	auto result = cvars->Dump(file, filter, false);
	file.close();

	console->Print("Dumped %i cvars to %s\n", result, path.c_str());
}
CON_COMMAND(sar_cvars_dump_doc, "sar_cvars_dump_doc - dumps all SAR cvars to a file\n") {
	auto filepath = fileSystem->FindFileSomewhere("cvars.md").value_or("cvars.md");
	std::ofstream file(filepath, std::ios::out | std::ios::trunc | std::ios::binary);
	if (!file.is_open()) {
		console->Print("Failed to open file!\n");
		return;
	}
	auto result = cvars->DumpDoc(file);
	file.close();

	console->Print("Dumped %i cvars to cvars.md!\n", result);
}
CON_COMMAND(sar_cvars_lock, "sar_cvars_lock - restores default flags of unlocked cvars\n") {
	cvars->Lock();
}
CON_COMMAND(sar_cvars_unlock, "sar_cvars_unlock - unlocks all special cvars\n") {
	cvars->Unlock();
}
CON_COMMAND(sar_cvarlist, "sar_cvarlist - lists all SAR cvars and unlocked engine cvars\n") {
	cvars->ListAll();
}
CON_COMMAND(sar_rename, "sar_rename <name> - changes your name\n") {
	if (args.ArgC() != 2) {
		return console->Print(sar_rename.ThisPtr()->m_pszHelpString);
	}

	Variable name("name");
	if (!!name) {
		name.DisableChange();
		name.SetValue(args[1]);
		name.EnableChange();
	}
}
CON_COMMAND(sar_exit, "sar_exit - removes all function hooks, registered commands and unloads the module\n") {
	sar.Unload();
}

#pragma region Unused callbacks
void SAR::Pause() {
}
void SAR::UnPause() {
}
const char *SAR::GetPluginDescription() {
	return SAR_PLUGIN_SIGNATURE;
}
void SAR::LevelInit(char const *pMapName) {
}
void SAR::ServerActivate(void *pEdictList, int edictCount, int clientMax) {
}
void SAR::GameFrame(bool simulating) {
}
void SAR::LevelShutdown() {
}
void SAR::ClientFullyConnect(void *pEdict) {
}
void SAR::ClientActive(void *pEntity) {
}
void SAR::ClientDisconnect(void *pEntity) {
}
void SAR::ClientPutInServer(void *pEntity, char const *playername) {
}
void SAR::SetCommandClient(int index) {
}
void SAR::ClientSettingsChanged(void *pEdict) {
}
int SAR::ClientConnect(bool *bAllowConnect, void *pEntity, const char *pszName, const char *pszAddress, char *reject, int maxrejectlen) {
	return 0;
}
int SAR::ClientCommand(void *pEntity, const void *&args) {
	return 0;
}
int SAR::NetworkIDValidated(const char *pszUserName, const char *pszNetworkID) {
	return 0;
}
void SAR::OnQueryCvarValueFinished(int iCookie, void *pPlayerEntity, int eStatus, const char *pCvarName, const char *pCvarValue) {
}
void SAR::OnEdictAllocated(void *edict) {
}
void SAR::OnEdictFreed(const void *edict) {
}
#pragma endregion
