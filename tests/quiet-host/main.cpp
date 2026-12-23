#include <Windows.h>
#include <shobjidl_core.h>

#include <Geode/Geode.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/modify/AppDelegate.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/MenuLayer.hpp>

#include <cstring>
#include <vector>

using namespace geode::prelude;

namespace {

// shobjidl_core.h declares the interface but not this class id.
constexpr CLSID kVirtualDesktopManager = {
    0xaa509086, 0x5ca9, 0x4c25, {0x8f, 0x95, 0x58, 0x9d, 0x3c, 0x07, 0xb4, 0x8a}};

// Only the copy made by Run-Isolated.ps1 has this name, so installing this mod
// into a normal game by mistake changes nothing.
bool isolated() {
    static bool value = [] {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring_view text(path);
        auto name = text.substr(text.find_last_of(L'\\') + 1);
        return name == L"AutoTextureReloaderTest.exe";
    }();
    return value;
}

HWND gameWindow() {
    struct Search { DWORD process; HWND window; } search{GetCurrentProcessId(), nullptr};
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto& search = *reinterpret_cast<Search*>(data);
        DWORD process = 0;
        GetWindowThreadProcessId(window, &process);
        if (process != search.process || GetWindow(window, GW_OWNER) || !IsWindowVisible(window)) return TRUE;
        search.window = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.window;
}

// Windows only lets a process move its own windows between virtual desktops,
// which is why this cannot be done by the script that starts the game.
void moveToSecondDesktop() {
    auto window = gameWindow();
    if (!window) return log::warn("no game window to move");

    constexpr auto key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops";
    DWORD size = 0;
    std::vector<unsigned char> ids;
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"VirtualDesktopIDs", RRF_RT_REG_BINARY, nullptr, nullptr, &size)
        == ERROR_SUCCESS) {
        ids.resize(size);
        if (RegGetValueW(HKEY_CURRENT_USER, key, L"VirtualDesktopIDs", RRF_RT_REG_BINARY, nullptr, ids.data(), &size)
            != ERROR_SUCCESS) ids.clear();
    }
    HRESULT moved = E_FAIL;
    if (ids.size() >= 2 * sizeof(GUID)) {
        GUID second{};
        std::memcpy(&second, ids.data() + sizeof(GUID), sizeof(GUID));
        auto apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IVirtualDesktopManager* desktops = nullptr;
        if (SUCCEEDED(CoCreateInstance(kVirtualDesktopManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&desktops)))) {
            moved = desktops->MoveWindowToDesktop(window, second);
            desktops->Release();
        }
        if (SUCCEEDED(apartment)) CoUninitialize();
    }
    // Without a second desktop, stay behind every other window instead.
    if (FAILED(moved)) SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    RECT area{};
    GetWindowRect(window, &area);
    log::info("quiet host: second desktop {}, window {}x{}",
        SUCCEEDED(moved) ? "used" : "unavailable, window sent to back",
        area.right - area.left, area.bottom - area.top);
}

} // namespace

class $modify(AppDelegate) {
    void setupGLView() {
        AppDelegate::setupGLView();
        if (!isolated()) return;
        moveToSecondDesktop();
        // A window on another desktop counts as background work. Keep Windows
        // from slowing it down, or timings would depend on where it sits.
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    }
};

class $modify(FMODAudioEngine) {
    void setupAudioEngine() {
        FMODAudioEngine::setupAudioEngine();
        if (!isolated() || !m_system) return;
        // The master group mutes everything the game plays later, whatever
        // volume it loads from its save.
        FMOD::ChannelGroup* master = nullptr;
        auto muted = m_system->getMasterChannelGroup(&master) == FMOD_OK && master && master->setMute(true) == FMOD_OK;
        log::info("quiet host: audio {}", muted ? "muted" : "could not be muted");
    }
};

class $modify(QuietSettings, GameManager) {
    void apply() {
        if (!isolated()) return;
        m_bgVolume = 0.f;
        m_sfxVolume = 0.f;
        setGameVariable("0025", true);  // windowed
        setGameVariable("0170", false); // borderless fullscreen
    }
    void dataLoaded(DS_Dictionary* dictionary) {
        GameManager::dataLoaded(dictionary);
        apply();
    }
    // Called instead when there is no save yet.
    void firstLoad() {
        GameManager::firstLoad();
        apply();
    }
};

class $modify(MenuLayer) {
    // A new save shows the terms notice over the menu until somebody clicks it.
    void showTOS() {
        if (!isolated()) MenuLayer::showTOS();
    }
};
