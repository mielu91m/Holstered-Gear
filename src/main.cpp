#include "PCH.h"

#include "Config.h"
#include "DisplayManager.h"
#include "Logger.h"
#include "OSFIntegration.h"
#include "Panel.h"
#include "SlotManager.h"

#include <atomic>
#include <cstdio>

//============= SFSE Entry Points =============
extern "C" DLLEXPORT constinit const SFSE::PluginVersionData SFSEPlugin_Version = []() noexcept {
    SFSE::PluginVersionData v{};
    v.PluginVersion({ static_cast<std::uint16_t>(Version::MAJOR),
        static_cast<std::uint16_t>(Version::MINOR),
        static_cast<std::uint16_t>(Version::PATCH), 0 });
    v.PluginName(Version::PROJECT.data());
    v.AuthorName("Flip-777 / Holstered Gear port");
    v.UsesSigScanning(false);
    v.UsesAddressLibrary(true);
    v.HasNoStructUse(false);
    v.IsLayoutDependent(true);
    v.CompatibleVersions({ SFSE::RUNTIME_LATEST });
    return v;
}();

extern "C" DLLEXPORT bool SFSEAPI SFSEPlugin_Query(const SFSE::QueryInterface* a_sfse, SFSE::PluginInfo* a_info) {
    if (!a_sfse) {
        return false;
    }
    a_info->infoVersion = SFSE::PluginInfo::kVersion;
    a_info->name = SFSEPlugin_Version.pluginName;
    a_info->version = SFSEPlugin_Version.pluginVersion;
    return a_sfse->RuntimeVersion() == SFSE::RUNTIME_LATEST;
}

namespace
{
    std::atomic<bool> g_ready{ false };

    // Raw SEH-safe trace used only during plugin load. CommonLibSF's own
    // logger is disabled (InitInfo::log = false) so nothing else touches this file.
    void BootTrace(const char* a_text) noexcept
    {
        char path[MAX_PATH]{};
        if (const char* profile = std::getenv("USERPROFILE"); profile) {
            _snprintf_s(path, sizeof(path), _TRUNCATE,
                "%s\\Documents\\My Games\\Starfield\\SFSE\\Logs\\HolsteredGear_boot.log", profile);
        } else {
            strcpy_s(path, "HolsteredGear_boot.log");
        }
        const HANDLE file = ::CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
        DWORD written = 0;
        ::WriteFile(file, a_text, static_cast<DWORD>(std::strlen(a_text)), &written, nullptr);
        ::WriteFile(file, "\r\n", 2, &written, nullptr);
        ::CloseHandle(file);
    }

    int GuardedInit(const SFSE::LoadInterface* a_intfc) noexcept
    {
        __try {
            SFSE::Init(a_intfc, SFSE::InitInfo{ .log = false });
            return 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return static_cast<int>(GetExceptionCode());
        }
    }

    int GuardedLoggerInit() noexcept
    {
        __try {
            logger::Initialize(Version::PROJECT);
            return 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return static_cast<int>(GetExceptionCode());
        }
    }

    int GuardedRegister(const SFSE::MessagingInterface* a_messaging,
        SFSE::MessagingInterface::EventCallback a_callback, bool* a_ok) noexcept
    {
        __try {
            *a_ok = a_messaging->RegisterListener(a_callback);
            return 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return static_cast<int>(GetExceptionCode());
        }
    }

    void MessageCallback(SFSE::MessagingInterface::Message* a_msg) {
        switch (a_msg->type) {
        case SFSE::MessagingInterface::kPostLoad:
            OSF::Init();
            break;
        case SFSE::MessagingInterface::kPostDataLoad:
            SFEngine::LoadPlacements();
            Slots::Load();
            Slots::Save();
            Display::RegisterSinks();
            Display::RegisterEquipSinkOnce();
            Display::InstallHotkeyPolling();
            g_ready = true;
            logger::info("Holstered Gear ready");
            break;
        default:
            break;
        }
    }
}

extern "C" DLLEXPORT bool SFSEAPI SFSEPlugin_Load(const SFSE::LoadInterface* a_sfse) {
    BootTrace("load: enter");

    char step[256]{};
    if (a_sfse) {
        _snprintf_s(step, sizeof(step), _TRUNCATE, "load: interface sfse=0x%08X runtime=0x%08X",
            a_sfse->SFSEVersion(), static_cast<std::uint32_t>(a_sfse->RuntimeVersion().pack()));
        BootTrace(step);
    } else {
        BootTrace("load: null interface");
        return false;
    }

    const int initCode = GuardedInit(a_sfse);
    _snprintf_s(step, sizeof(step), _TRUNCATE, "load: SFSE::Init code=0x%08X", static_cast<unsigned>(initCode));
    BootTrace(step);
    if (initCode != 0) {
        return false;
    }

    const int logCode = GuardedLoggerInit();
    _snprintf_s(step, sizeof(step), _TRUNCATE, "load: logger code=0x%08X", static_cast<unsigned>(logCode));
    BootTrace(step);

    logger::info("Holstered Gear v{}.{}.{} loading", Version::MAJOR, Version::MINOR, Version::PATCH);

    const auto* messaging = SFSE::GetMessagingInterface();
    _snprintf_s(step, sizeof(step), _TRUNCATE, "load: messaging=%p", static_cast<const void*>(messaging));
    BootTrace(step);
    if (!messaging) {
        logger::critical("cannot get messaging interface");
        BootTrace("load: no messaging interface, aborting");
        return false;
    }

    bool registered = false;
    const int regCode = GuardedRegister(messaging, MessageCallback, &registered);
    _snprintf_s(step, sizeof(step), _TRUNCATE, "load: register code=0x%08X ok=%d",
        static_cast<unsigned>(regCode), registered ? 1 : 0);
    BootTrace(step);
    if (regCode != 0 || !registered) {
        logger::critical("cannot register message listener");
        return false;
    }

    BootTrace("load: exit ok");
    return true;
}

//============= Mod API (VisibleFavorites-compatible) =============
extern "C" DLLEXPORT void HolsteredGear_SetVisible(bool a_visible) {
    Display::SetHideAll(!a_visible);
}

extern "C" DLLEXPORT void HolsteredGear_SetVisible3rd(bool a_visible) {
    Display::SetModThirdPerson(a_visible);
}

extern "C" DLLEXPORT void VisibleFavorites_SetVisible(bool a_visible) {
    HolsteredGear_SetVisible(a_visible);
}

extern "C" DLLEXPORT void VisibleFavorites_SetVisible3rd(bool a_visible) {
    HolsteredGear_SetVisible3rd(a_visible);
}
