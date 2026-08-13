#include <obs-module.h>
#include <obs-frontend-api.h>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("droidcam-konb-controller", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
    return "DroidCam controller for Konb keypad/knobs. Uses Windows RegisterHotKey "
           "for knob input and bypasses OBS hotkey capture for rotary controls.";
}

namespace {

constexpr int PORT_MIN = 4747;
constexpr int PORT_MAX = 4799;
constexpr int ZOOM_STEP = 5;
constexpr int EV_STEP = 5;

std::atomic<int> g_current_port{4747};
std::atomic<int> g_zoom_level{0};
std::atomic<int> g_ev_level{0};

enum class Command {
    ZoomUp,
    ZoomDown,
    ZoomZero,
    ZoomFifty,
    EvUp,
    EvDown,
    EvZero,
    ResetFocus,
    Quit
};

std::mutex g_queue_mutex;
std::condition_variable g_queue_cv;
std::deque<Command> g_queue;

std::thread g_worker_thread;
std::thread g_hotkey_thread;
std::atomic<bool> g_running{false};
DWORD g_hotkey_thread_id = 0;

obs_hotkey_id g_zoom_zero_id = OBS_INVALID_HOTKEY_ID;
obs_hotkey_id g_zoom_fifty_id = OBS_INVALID_HOTKEY_ID;
obs_hotkey_id g_ev_zero_id = OBS_INVALID_HOTKEY_ID;
obs_hotkey_id g_focus_reset_id = OBS_INVALID_HOTKEY_ID;

constexpr const char *SAVE_ROOT = "droidcam_konb_native";
constexpr const char *HK_ZOOM_ZERO = "droidcam_native_zoom_zero";
constexpr const char *HK_ZOOM_FIFTY = "droidcam_native_zoom_fifty";
constexpr const char *HK_EV_ZERO = "droidcam_native_ev_zero";
constexpr const char *HK_FOCUS_RESET = "droidcam_native_focus_reset";

void enqueue(Command cmd)
{
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        g_queue.push_back(cmd);
    }
    g_queue_cv.notify_one();
}

#ifdef _WIN32

bool http_put(int port, const std::wstring &path)
{
    HINTERNET session = WinHttpOpen(
        L"DroidCamKonbOBS/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);

    if (!session)
        return false;

    WinHttpSetTimeouts(session, 150, 150, 250, 350);

    HINTERNET connect = WinHttpConnect(
        session, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0);

    if (!connect) {
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connect,
        L"PUT",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0);

    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return false;
    }

    bool ok = false;

    if (WinHttpSendRequest(
            request,
            WINHTTP_NO_ADDITIONAL_HEADERS,
            0,
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0) &&
        WinHttpReceiveResponse(request, nullptr)) {

        DWORD status = 0;
        DWORD status_size = sizeof(status);

        if (WinHttpQueryHeaders(
                request,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status,
                &status_size,
                WINHTTP_NO_HEADER_INDEX)) {
            ok = status >= 200 && status < 400;
        }
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

bool send_with_auto_port(const std::wstring &path)
{
    int current = g_current_port.load();

    if (http_put(current, path))
        return true;

    blog(LOG_INFO,
         "[DroidCam Konb] Port %d unavailable. Searching %d-%d...",
         current, PORT_MIN, PORT_MAX);

    for (int port = PORT_MIN; port <= PORT_MAX; ++port) {
        if (port == current)
            continue;

        if (http_put(port, path)) {
            g_current_port.store(port);
            blog(LOG_INFO, "[DroidCam Konb] DroidCam found on port %d", port);
            return true;
        }
    }

    blog(LOG_WARNING,
         "[DroidCam Konb] DroidCam not found on ports %d-%d",
         PORT_MIN, PORT_MAX);
    return false;
}

std::wstring zoom_path(int level)
{
    return L"/v2/camera/zoom_level/" + std::to_wstring(level);
}

std::wstring ev_path(int level)
{
    return L"/v2/camera/ev_level/" + std::to_wstring(level);
}

bool set_zoom(int target)
{
    if (target < 0) target = 0;
    if (target > 100) target = 100;

    if (send_with_auto_port(zoom_path(target))) {
        g_zoom_level.store(target);
        blog(LOG_INFO, "[DroidCam Konb] Zoom = %d", target);
        return true;
    }
    return false;
}

bool set_ev(int target)
{
    if (target < 0) target = 0;
    if (target > 100) target = 100;

    if (send_with_auto_port(ev_path(target))) {
        g_ev_level.store(target);
        blog(LOG_INFO, "[DroidCam Konb] EV = %d", target);
        return true;
    }
    return false;
}

void reset_focus()
{
    if (!send_with_auto_port(L"/v1/camera/autofocus_mode/3"))
        return;

    Sleep(250);

    if (send_with_auto_port(L"/v1/camera/autofocus_mode/2"))
        blog(LOG_INFO, "[DroidCam Konb] Focus reset: mode 3 -> 2");
}

void worker_proc()
{
    while (g_running.load()) {
        Command cmd;

        {
            std::unique_lock<std::mutex> lock(g_queue_mutex);
            g_queue_cv.wait(lock, [] {
                return !g_queue.empty() || !g_running.load();
            });

            if (!g_running.load() && g_queue.empty())
                break;

            cmd = g_queue.front();
            g_queue.pop_front();
        }

        if (cmd == Command::Quit)
            break;

        switch (cmd) {
        case Command::ZoomUp:
            set_zoom(g_zoom_level.load() + ZOOM_STEP);
            break;
        case Command::ZoomDown:
            set_zoom(g_zoom_level.load() - ZOOM_STEP);
            break;
        case Command::ZoomZero:
            set_zoom(0);
            break;
        case Command::ZoomFifty:
            set_zoom(50);
            break;
        case Command::EvUp:
            set_ev(g_ev_level.load() + EV_STEP);
            break;
        case Command::EvDown:
            set_ev(g_ev_level.load() - EV_STEP);
            break;
        case Command::EvZero:
            set_ev(0);
            break;
        case Command::ResetFocus:
            reset_focus();
            break;
        case Command::Quit:
            break;
        }
    }
}

struct GlobalHotkey {
    const wchar_t *atom_name;
    UINT vk;
    Command command;
    ATOM atom = 0;
    bool registered = false;
};

GlobalHotkey g_global_hotkeys[] = {
    {L"DroidCamKonb.ZoomUp",   VK_F8, Command::ZoomUp},
    {L"DroidCamKonb.ZoomDown", VK_F6, Command::ZoomDown},
    {L"DroidCamKonb.EvUp",     VK_F4, Command::EvUp},
    {L"DroidCamKonb.EvDown",   VK_F2, Command::EvDown},
};

void unregister_global_hotkeys()
{
    for (auto &hk : g_global_hotkeys) {
        if (hk.registered) {
            UnregisterHotKey(nullptr, hk.atom);
            hk.registered = false;
        }

        if (hk.atom != 0) {
            GlobalDeleteAtom(hk.atom);
            hk.atom = 0;
        }
    }
}

void hotkey_proc()
{
    g_hotkey_thread_id = GetCurrentThreadId();

    MSG msg;
    PeekMessage(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    const UINT modifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT;

    for (auto &hk : g_global_hotkeys) {
        hk.atom = GlobalAddAtomW(hk.atom_name);

        if (hk.atom == 0) {
            blog(LOG_ERROR,
                 "[DroidCam Konb] GlobalAddAtom failed for knob hotkey.");
            continue;
        }

        hk.registered = RegisterHotKey(nullptr, hk.atom, modifiers, hk.vk) != FALSE;

        if (hk.registered) {
            blog(LOG_INFO,
                 "[DroidCam Konb] Registered global knob hotkey: Ctrl+Alt+Shift+F%d",
                 static_cast<int>(hk.vk - VK_F1 + 1));
        } else {
            DWORD err = GetLastError();
            blog(LOG_ERROR,
                 "[DroidCam Konb] FAILED to register Ctrl+Alt+Shift+F%d (Win32 error %lu). "
                 "Another program may already own this hotkey.",
                 static_cast<int>(hk.vk - VK_F1 + 1),
                 static_cast<unsigned long>(err));
        }
    }

    while (g_running.load() && GetMessage(&msg, nullptr, 0, 0) > 0) {
        if (msg.message != WM_HOTKEY)
            continue;

        for (const auto &hk : g_global_hotkeys) {
            if (hk.registered && static_cast<ATOM>(msg.wParam) == hk.atom) {
                enqueue(hk.command);
                break;
            }
        }
    }

    unregister_global_hotkeys();
    g_hotkey_thread_id = 0;
}

#else

void worker_proc() {}
void hotkey_proc() {}

#endif

void frontend_hotkey_cb(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
    if (!pressed)
        return;

    const auto cmd = static_cast<Command>(reinterpret_cast<intptr_t>(data));
    enqueue(cmd);
}

void register_obs_hotkeys()
{
    g_zoom_zero_id = obs_hotkey_register_frontend(
        HK_ZOOM_ZERO,
        "DroidCam Native: Zoom 0%",
        frontend_hotkey_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(Command::ZoomZero)));

    g_zoom_fifty_id = obs_hotkey_register_frontend(
        HK_ZOOM_FIFTY,
        "DroidCam Native: Zoom 50%",
        frontend_hotkey_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(Command::ZoomFifty)));

    g_ev_zero_id = obs_hotkey_register_frontend(
        HK_EV_ZERO,
        "DroidCam Native: Brightness / EV 0%",
        frontend_hotkey_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(Command::EvZero)));

    g_focus_reset_id = obs_hotkey_register_frontend(
        HK_FOCUS_RESET,
        "DroidCam Native: Reset Focus (3 -> 2)",
        frontend_hotkey_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(Command::ResetFocus)));
}

void unregister_obs_hotkeys()
{
    if (g_zoom_zero_id != OBS_INVALID_HOTKEY_ID)
        obs_hotkey_unregister(g_zoom_zero_id);
    if (g_zoom_fifty_id != OBS_INVALID_HOTKEY_ID)
        obs_hotkey_unregister(g_zoom_fifty_id);
    if (g_ev_zero_id != OBS_INVALID_HOTKEY_ID)
        obs_hotkey_unregister(g_ev_zero_id);
    if (g_focus_reset_id != OBS_INVALID_HOTKEY_ID)
        obs_hotkey_unregister(g_focus_reset_id);

    g_zoom_zero_id = OBS_INVALID_HOTKEY_ID;
    g_zoom_fifty_id = OBS_INVALID_HOTKEY_ID;
    g_ev_zero_id = OBS_INVALID_HOTKEY_ID;
    g_focus_reset_id = OBS_INVALID_HOTKEY_ID;
}

void save_load_hotkeys(obs_data_t *save_data, bool saving, void *)
{
    obs_data_t *root = nullptr;

    if (saving) {
        root = obs_data_create();

        auto save_one = [root](const char *name, obs_hotkey_id id) {
            obs_data_array_t *arr = obs_hotkey_save(id);
            obs_data_set_array(root, name, arr);
            obs_data_array_release(arr);
        };

        save_one(HK_ZOOM_ZERO, g_zoom_zero_id);
        save_one(HK_ZOOM_FIFTY, g_zoom_fifty_id);
        save_one(HK_EV_ZERO, g_ev_zero_id);
        save_one(HK_FOCUS_RESET, g_focus_reset_id);

        obs_data_set_obj(save_data, SAVE_ROOT, root);
        obs_data_release(root);
        return;
    }

    root = obs_data_get_obj(save_data, SAVE_ROOT);
    if (!root)
        return;

    auto load_one = [root](const char *name, obs_hotkey_id id) {
        obs_data_array_t *arr = obs_data_get_array(root, name);
        if (arr) {
            obs_hotkey_load(id, arr);
            obs_data_array_release(arr);
        }
    };

    load_one(HK_ZOOM_ZERO, g_zoom_zero_id);
    load_one(HK_ZOOM_FIFTY, g_zoom_fifty_id);
    load_one(HK_EV_ZERO, g_ev_zero_id);
    load_one(HK_FOCUS_RESET, g_focus_reset_id);

    obs_data_release(root);
}

} // namespace

bool obs_module_load(void)
{
#ifndef _WIN32
    blog(LOG_ERROR, "[DroidCam Konb] This plugin currently supports Windows only.");
    return false;
#else
    register_obs_hotkeys();
    obs_frontend_add_save_callback(save_load_hotkeys, nullptr);

    g_running.store(true);
    g_worker_thread = std::thread(worker_proc);
    g_hotkey_thread = std::thread(hotkey_proc);

    blog(LOG_INFO, "[DroidCam Konb] Native plugin loaded.");
    blog(LOG_INFO, "[DroidCam Konb] Knob mappings:");
    blog(LOG_INFO, "[DroidCam Konb] Ctrl+Alt+Shift+F8 = Zoom +5");
    blog(LOG_INFO, "[DroidCam Konb] Ctrl+Alt+Shift+F6 = Zoom -5");
    blog(LOG_INFO, "[DroidCam Konb] Ctrl+Alt+Shift+F4 = EV +5");
    blog(LOG_INFO, "[DroidCam Konb] Ctrl+Alt+Shift+F2 = EV -5");
    return true;
#endif
}

void obs_module_unload(void)
{
#ifdef _WIN32
    obs_frontend_remove_save_callback(save_load_hotkeys, nullptr);
    unregister_obs_hotkeys();

    g_running.store(false);

    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        g_queue.push_back(Command::Quit);
    }
    g_queue_cv.notify_all();

    if (g_hotkey_thread_id != 0)
        PostThreadMessage(g_hotkey_thread_id, WM_QUIT, 0, 0);

    if (g_hotkey_thread.joinable())
        g_hotkey_thread.join();

    if (g_worker_thread.joinable())
        g_worker_thread.join();

    blog(LOG_INFO, "[DroidCam Konb] Native plugin unloaded.");
#endif
}
