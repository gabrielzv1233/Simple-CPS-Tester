#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <memory>

#pragma comment(lib, "winmm.lib")

constexpr double kCpsValueUpdateIntervalMs = 10.0; // MS between live CPS updates
constexpr double kWindowMaxRefreshRateHz = 30.0; // Window refresh rate cap.
constexpr double kPeakSpreadWindowMs = 1000.0; // Rolling verification window for Peak CPS. Lower reacts faster; higher is steadier.
// 1000ms should be essentially perfect, but larger values mean you have to be clicking longer for it to start reading off the live value (at 1000ms this is about 1 second)


constexpr UINT ui_timer_interval_ms(double refresh_rate_hz) {
    double safe_refresh_rate_hz = refresh_rate_hz > 0.0 ? refresh_rate_hz : 1000.0;
    double interval_ms = 1000.0 / safe_refresh_rate_hz;
    UINT rounded_up_interval_ms = static_cast<UINT>(interval_ms);
    if (static_cast<double>(rounded_up_interval_ms) < interval_ms) {
        ++rounded_up_interval_ms;
    }

    return rounded_up_interval_ms > 0 ? rounded_up_interval_ms : 1U;
}

constexpr size_t kTimestampCapacity = 131072;
constexpr size_t kRecentIntervalSampleCount = 32;
constexpr size_t kMinMicroburstSafeClickCount = 10;
constexpr double kBurstGapRatio = 0.25;
constexpr double kBurstGapThresholdCeilingMs = 1.0;
constexpr size_t kLiveClusterSampleCount = 16;
constexpr size_t kMaxLiveClickSamples = 256;
constexpr double kLiveClusterGapFloorMs = 0.05;
constexpr double kLiveClusterGapCeilingMs = 1.0;
constexpr UINT_PTR kUiTimerId = 1;
constexpr UINT kUiTimerMs = ui_timer_interval_ms(kWindowMaxRefreshRateHz);
constexpr UINT kInputResetMessage = WM_APP + 1;
constexpr UINT kInputShutdownMessage = WM_APP + 2;
constexpr DWORD kInputReadyTimeoutMs = 5000;

const wchar_t kMainWindowClassName[] = L"RawCPSTesterWindow";
const wchar_t kInputWindowClassName[] = L"RawCPSTesterInputWindow";

constexpr int kDefaultWindowWidth = 300;
constexpr int kDefaultWindowHeight = 200;

constexpr int kPaddingLeft = 0;
constexpr int kPaddingRight = 0;
constexpr int kPaddingTop = 0;
constexpr int kPaddingBottom = 0;

constexpr int kLayoutOffsetX = 0;
constexpr int kLayoutOffsetY = 0;

constexpr int kMainFontPx = 40;
constexpr int kSubFontPx = 20;
constexpr int kHintFontPx = 18;

constexpr double kMainTextScale = 1.00;
constexpr double kSubTextScale = 1.00;
constexpr double kHintTextScale = 1.00;

constexpr int kMainToSubSpacingPx = 0;
constexpr int kSubLineSpacingPx = 0;
constexpr int kHintBottomGapPx = 8;

constexpr COLORREF kBackgroundColor = RGB(18, 18, 18);
constexpr COLORREF kMainTextColor = RGB(245, 245, 245);
constexpr COLORREF kSubTextColor = RGB(165, 165, 165);
constexpr COLORREF kHintTextColor = RGB(120, 120, 120);

struct TimestampRing {
    std::array<double, kTimestampCapacity> data{};
    size_t head = 0;
    size_t size = 0;

    void clear() {
        head = 0;
        size = 0;
    }

    void push_back(double value) {
        if (size < kTimestampCapacity) {
            data[(head + size) % kTimestampCapacity] = value;
            ++size;
            return;
        }

        data[head] = value;
        head = (head + 1) % kTimestampCapacity;
    }

    void pop_front() {
        if (!size) {
            return;
        }

        head = (head + 1) % kTimestampCapacity;
        --size;
    }

    double front() const {
        return data[head];
    }

    double operator[](size_t index) const {
        return data[(head + index) % kTimestampCapacity];
    }
};

struct Snapshot {
    double instant_cps = 0.0;
    double peak_cps = 0.0;
    double ms_since_last_click = -1.0;
    unsigned long long total_clicks = 0;
};

struct AppState {
    SRWLOCK stats_lock = SRWLOCK_INIT;
    TimestampRing click_times_ms;
    unsigned long long total_clicks = 0;
    double peak_cps = 0.0;
    double last_click_time_ms = -1.0;
    double cached_live_cps = 0.0;
    double last_live_cps_update_ms = -1.0;
    HINSTANCE instance = nullptr;
    HANDLE input_thread = nullptr;
    HANDLE input_ready_event = nullptr;
    HWND input_hwnd = nullptr;
    DWORD input_thread_id = 0;
    bool input_ready = false;
    bool input_registration_failed = false;
    HFONT main_font = nullptr;
    HFONT sub_font = nullptr;
    HFONT hint_font = nullptr;
    HBRUSH bg_brush = nullptr;
    HDC backbuffer_dc = nullptr;
    HBITMAP backbuffer_bitmap = nullptr;
    HGDIOBJ backbuffer_old_bitmap = nullptr;
    int backbuffer_width = 0;
    int backbuffer_height = 0;
    bool timer_resolution_started = false;
    LARGE_INTEGER qpc_frequency{};
};

int scaled_font_height(int px, double scale) {
    int value = static_cast<int>(px * scale);
    if (value < 1) {
        value = 1;
    }

    return -value;
}

double now_ms(const AppState* state) {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) * 1000.0 / static_cast<double>(state->qpc_frequency.QuadPart);
}

HFONT make_font(int height, int weight) {
    return CreateFontW(
        height,
        0,
        0,
        0,
        weight,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_OUTLINE_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        VARIABLE_PITCH,
        L"Segoe UI"
    );
}

int get_font_height(HDC hdc, HFONT font) {
    HGDIOBJ old_font = SelectObject(hdc, font);
    TEXTMETRICW tm{};
    GetTextMetricsW(hdc, &tm);
    SelectObject(hdc, old_font);
    return tm.tmHeight;
}

void draw_text_centered(HDC hdc, const wchar_t* text, int y, HFONT font, COLORREF color, const RECT& bounds) {
    HGDIOBJ old_font = SelectObject(hdc, font);
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);

    SIZE size{};
    int len = lstrlenW(text);
    GetTextExtentPoint32W(hdc, text, len, &size);

    int x = bounds.left + ((bounds.right - bounds.left) - size.cx) / 2;
    TextOutW(hdc, x, y, text, len);

    SelectObject(hdc, old_font);
}

void release_backbuffer(AppState* state) {
    if (!state) {
        return;
    }

    if (state->backbuffer_dc && state->backbuffer_bitmap) {
        SelectObject(state->backbuffer_dc, state->backbuffer_old_bitmap);
        DeleteObject(state->backbuffer_bitmap);
    }

    state->backbuffer_bitmap = nullptr;
    state->backbuffer_old_bitmap = nullptr;
    state->backbuffer_width = 0;
    state->backbuffer_height = 0;

    if (state->backbuffer_dc) {
        DeleteDC(state->backbuffer_dc);
        state->backbuffer_dc = nullptr;
    }
}

bool ensure_backbuffer(AppState* state, HDC target_dc, int width, int height) {
    if (!state || width <= 0 || height <= 0) {
        return false;
    }

    if (!state->backbuffer_dc) {
        state->backbuffer_dc = CreateCompatibleDC(target_dc);
        if (!state->backbuffer_dc) {
            return false;
        }
    }

    if (state->backbuffer_bitmap &&
        state->backbuffer_width == width &&
        state->backbuffer_height == height) {
        return true;
    }

    if (state->backbuffer_bitmap) {
        SelectObject(state->backbuffer_dc, state->backbuffer_old_bitmap);
        DeleteObject(state->backbuffer_bitmap);
        state->backbuffer_bitmap = nullptr;
        state->backbuffer_old_bitmap = nullptr;
    }

    HBITMAP new_bitmap = CreateCompatibleBitmap(target_dc, width, height);
    if (!new_bitmap) {
        release_backbuffer(state);
        return false;
    }

    state->backbuffer_old_bitmap = SelectObject(state->backbuffer_dc, new_bitmap);
    state->backbuffer_bitmap = new_bitmap;
    state->backbuffer_width = width;
    state->backbuffer_height = height;
    return true;
}

void prune_old_clicks(AppState* state, double current_ms) {
    double cutoff = current_ms - kPeakSpreadWindowMs;
    while (state->click_times_ms.size && state->click_times_ms.front() < cutoff) {
        state->click_times_ms.pop_front();
    }
}

size_t find_recent_start_index(const TimestampRing& ring, double cutoff_ms) {
    size_t start_index = 0;
    while (start_index < ring.size && ring[start_index] < cutoff_ms) {
        ++start_index;
    }

    return start_index;
}

double recent_avg_interval_ms(const TimestampRing& ring, size_t start_index) {
    size_t count_in_window = ring.size > start_index ? ring.size - start_index : 0;
    if (count_in_window < 2) {
        return -1.0;
    }

    size_t start = count_in_window > kRecentIntervalSampleCount ? ring.size - kRecentIntervalSampleCount : start_index + 1;
    std::array<double, kRecentIntervalSampleCount> intervals{};
    size_t interval_count = 0;
    double max_interval_ms = 0.0;

    for (size_t i = start; i < ring.size; ++i) {
        double d = ring[i] - ring[i - 1];
        if (d > 0.0) {
            intervals[interval_count++] = d;
            if (d > max_interval_ms) {
                max_interval_ms = d;
            }
        }
    }

    if (!interval_count) {
        return -1.0;
    }

    if (max_interval_ms < kBurstGapThresholdCeilingMs && count_in_window < kMinMicroburstSafeClickCount) {
        return -1.0;
    }

    double significant_gap_cutoff_ms = std::min(max_interval_ms * kBurstGapRatio, kBurstGapThresholdCeilingMs);
    double sum = 0.0;
    size_t count = 0;

    for (size_t i = 0; i < interval_count; ++i) {
        double d = intervals[i];
        if (d >= significant_gap_cutoff_ms) {
            sum += d;
            ++count;
        }
    }

    if (!count) {
        return -1.0;
    }

    return sum / static_cast<double>(count);
}

double compute_verified_window_cps(const TimestampRing& ring, size_t start_index, double current_ms) {
    double window_ms = kPeakSpreadWindowMs > 0.0 ? kPeakSpreadWindowMs : 1000.0;
    double cps_scale = 1000.0 / window_ms;
    size_t count = ring.size > start_index ? ring.size - start_index : 0;
    if (count == 0) {
        return 0.0;
    }

    if (count == 1) {
        double remaining_ms = (ring[start_index] + window_ms) - current_ms;
        return std::clamp(remaining_ms / window_ms, 0.0, 1.0) * cps_scale;
    }

    double cps = static_cast<double>(count) * cps_scale;
    double avg_interval_ms = recent_avg_interval_ms(ring, start_index);
    if (avg_interval_ms > 0.0) {
        double cutoff = current_ms - window_ms;
        double oldest_gap_ms = ring[start_index] - cutoff;
        if (oldest_gap_ms > 0.0) {
            cps -= std::clamp(oldest_gap_ms / avg_interval_ms, 0.0, 1.0) * cps_scale;
        }
    }

    if (cps < 0.0) {
        cps = 0.0;
    }

    return cps;
}

void push_live_cluster(
    std::array<double, kLiveClusterSampleCount>& cluster_starts_ms,
    std::array<size_t, kLiveClusterSampleCount>& cluster_click_counts,
    size_t& cluster_count,
    double cluster_start_ms,
    size_t click_count
) {
    if (cluster_count < kLiveClusterSampleCount) {
        cluster_starts_ms[cluster_count] = cluster_start_ms;
        cluster_click_counts[cluster_count] = click_count;
        ++cluster_count;
        return;
    }

    for (size_t i = 1; i < cluster_count; ++i) {
        cluster_starts_ms[i - 1] = cluster_starts_ms[i];
        cluster_click_counts[i - 1] = cluster_click_counts[i];
    }

    cluster_starts_ms[cluster_count - 1] = cluster_start_ms;
    cluster_click_counts[cluster_count - 1] = click_count;
}

double estimate_live_cps(const TimestampRing& ring, size_t start_index, double current_ms, double ms_since_last_click, double fallback_cps) {
    size_t count_in_window = ring.size > start_index ? ring.size - start_index : 0;
    if (count_in_window == 0) {
        return 0.0;
    }

    if (count_in_window == 1) {
        return fallback_cps;
    }

    size_t start = count_in_window > kMaxLiveClickSamples ? ring.size - kMaxLiveClickSamples : start_index;
    double max_gap_ms = 0.0;
    for (size_t i = start + 1; i < ring.size; ++i) {
        double gap_ms = ring[i] - ring[i - 1];
        if (gap_ms > max_gap_ms) {
            max_gap_ms = gap_ms;
        }
    }

    double cluster_gap_threshold_ms = std::clamp(
        max_gap_ms * kBurstGapRatio,
        kLiveClusterGapFloorMs,
        kLiveClusterGapCeilingMs
    );

    std::array<double, kLiveClusterSampleCount> cluster_starts_ms{};
    std::array<size_t, kLiveClusterSampleCount> cluster_click_counts{};
    size_t cluster_count = 0;

    double cluster_start_ms = ring[start];
    size_t cluster_click_count = 1;

    for (size_t i = start + 1; i < ring.size; ++i) {
        double gap_ms = ring[i] - ring[i - 1];
        if (gap_ms <= cluster_gap_threshold_ms) {
            ++cluster_click_count;
            continue;
        }

        push_live_cluster(
            cluster_starts_ms,
            cluster_click_counts,
            cluster_count,
            cluster_start_ms,
            cluster_click_count
        );
        cluster_start_ms = ring[i];
        cluster_click_count = 1;
    }

    push_live_cluster(
        cluster_starts_ms,
        cluster_click_counts,
        cluster_count,
        cluster_start_ms,
        cluster_click_count
    );

    if (cluster_count < 2) {
        return fallback_cps;
    }

    size_t total_clicks = 0;
    for (size_t i = 0; i < cluster_count; ++i) {
        total_clicks += cluster_click_counts[i];
    }

    double span_ms = cluster_starts_ms[cluster_count - 1] - cluster_starts_ms[0];
    if (span_ms <= 0.0) {
        return fallback_cps;
    }

    double avg_cycle_ms = span_ms / static_cast<double>(cluster_count - 1);
    double idle_ms = ms_since_last_click >= 0.0 ? ms_since_last_click : current_ms - ring[ring.size - 1];
    if (idle_ms < 0.0) {
        idle_ms = 0.0;
    }

    double effective_window_ms = span_ms + avg_cycle_ms + idle_ms;
    if (effective_window_ms <= 0.0) {
        return fallback_cps;
    }

    return static_cast<double>(total_clicks) * 1000.0 / effective_window_ms;
}

void update_verified_peak_locked(AppState* state, double current_ms) {
    prune_old_clicks(state, current_ms);
    double verified_cps = compute_verified_window_cps(state->click_times_ms, 0, current_ms);
    if (verified_cps > state->peak_cps) {
        state->peak_cps = verified_cps;
    }
}

Snapshot get_snapshot(AppState* state, double current_ms) {
    Snapshot snapshot{};
    bool should_refresh_live_cps =
        state->last_live_cps_update_ms < 0.0 ||
        kCpsValueUpdateIntervalMs <= 0.0 ||
        (current_ms - state->last_live_cps_update_ms) >= kCpsValueUpdateIntervalMs;
    double live_cps = state->cached_live_cps;

    AcquireSRWLockShared(&state->stats_lock);
    snapshot.total_clicks = state->total_clicks;
    snapshot.peak_cps = state->peak_cps;

    if (state->last_click_time_ms >= 0.0) {
        snapshot.ms_since_last_click = current_ms - state->last_click_time_ms;
        if (snapshot.ms_since_last_click < 0.0) {
            snapshot.ms_since_last_click = 0.0;
        }
    }

    if (snapshot.ms_since_last_click >= 0.0 && snapshot.ms_since_last_click < kPeakSpreadWindowMs) {
        size_t start_index = find_recent_start_index(
            state->click_times_ms,
            current_ms - kPeakSpreadWindowMs
        );
        double verified_cps = compute_verified_window_cps(state->click_times_ms, start_index, current_ms);
        if (should_refresh_live_cps) {
            live_cps = estimate_live_cps(
                state->click_times_ms,
                start_index,
                current_ms,
                snapshot.ms_since_last_click,
                verified_cps
            );
        }
    }
    else if (snapshot.ms_since_last_click >= kPeakSpreadWindowMs) {
        live_cps = 0.0;
    }
    ReleaseSRWLockShared(&state->stats_lock);

    if (should_refresh_live_cps) {
        state->cached_live_cps = live_cps;
        state->last_live_cps_update_ms = current_ms;
    }

    snapshot.instant_cps = state->cached_live_cps;
    return snapshot;
}

void register_click_locked(AppState* state, double t_ms) {
    state->click_times_ms.push_back(t_ms);
    ++state->total_clicks;
    state->last_click_time_ms = t_ms;
    update_verified_peak_locked(state, t_ms);
}

void process_raw_input_message_locked(AppState* state, LPARAM lparam) {
    RAWINPUT raw{};
    UINT size = sizeof(raw);

    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != size) {
        return;
    }

    if (raw.header.dwType != RIM_TYPEMOUSE) {
        return;
    }

    if (raw.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) {
        register_click_locked(state, now_ms(state));
    }
}

void drain_pending_raw_input_messages(HWND hwnd, AppState* state, LPARAM first_lparam) {
    AcquireSRWLockExclusive(&state->stats_lock);
    process_raw_input_message_locked(state, first_lparam);

    MSG msg{};
    while (PeekMessageW(&msg, hwnd, WM_INPUT, WM_INPUT, PM_REMOVE)) {
        process_raw_input_message_locked(state, msg.lParam);
        if (GET_RAWINPUT_CODE_WPARAM(msg.wParam) == RIM_INPUT) {
            DefWindowProcW(hwnd, WM_INPUT, msg.wParam, msg.lParam);
        }
    }
    ReleaseSRWLockExclusive(&state->stats_lock);
}

bool register_raw_mouse(HWND hwnd) {
    RAWINPUTDEVICE device{};
    device.usUsagePage = 0x01;
    device.usUsage = 0x02;
    device.dwFlags = RIDEV_INPUTSINK;
    device.hwndTarget = hwnd;
    return RegisterRawInputDevices(&device, 1, sizeof(device)) == TRUE;
}

void reset_shared_stats_locked(AppState* state) {
    state->click_times_ms.clear();
    state->peak_cps = 0.0;
    state->last_click_time_ms = -1.0;
    state->total_clicks = 0;
}

void discard_pending_raw_input(HWND hwnd) {
    MSG msg{};
    while (PeekMessageW(&msg, hwnd, WM_INPUT, WM_INPUT, PM_REMOVE)) {
    }
}

LRESULT CALLBACK input_window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    AppState* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_NCCREATE: {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }

    case WM_CREATE: {
        if (!state) {
            return -1;
        }

        state->input_hwnd = hwnd;
        state->input_ready = true;
        state->input_registration_failed = !register_raw_mouse(hwnd);
        if (state->input_ready_event) {
            SetEvent(state->input_ready_event);
        }

        return state->input_registration_failed ? -1 : 0;
    }

    case WM_INPUT: {
        if (state) {
            drain_pending_raw_input_messages(hwnd, state, lparam);
        }

        if (GET_RAWINPUT_CODE_WPARAM(wparam) == RIM_INPUT) {
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }

        return 0;
    }

    case kInputResetMessage: {
        if (!state) {
            return 0;
        }

        discard_pending_raw_input(hwnd);
        AcquireSRWLockExclusive(&state->stats_lock);
        reset_shared_stats_locked(state);
        ReleaseSRWLockExclusive(&state->stats_lock);
        return 0;
    }

    case kInputShutdownMessage: {
        DestroyWindow(hwnd);
        return 0;
    }

    case WM_DESTROY: {
        if (state) {
            state->input_hwnd = nullptr;
        }

        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

DWORD WINAPI input_thread_proc(LPVOID param) {
    auto* state = static_cast<AppState*>(param);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = state->instance;
    wc.lpfnWndProc = input_window_proc;
    wc.lpszClassName = kInputWindowClassName;

    if (!RegisterClassExW(&wc)) {
        DWORD error = GetLastError();
        if (error != ERROR_CLASS_ALREADY_EXISTS) {
            state->input_ready = true;
            state->input_registration_failed = true;
            if (state->input_ready_event) {
                SetEvent(state->input_ready_event);
            }
            return 1;
        }
    }

    HWND hwnd = CreateWindowExW(
        0,
        kInputWindowClassName,
        L"",
        WS_POPUP,
        0,
        0,
        0,
        0,
        nullptr,
        nullptr,
        state->instance,
        state
    );

    if (!hwnd) {
        state->input_ready = true;
        state->input_registration_failed = true;
        if (state->input_ready_event) {
            SetEvent(state->input_ready_event);
        }
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        DispatchMessageW(&msg);
    }

    return 0;
}

bool start_input_thread(AppState* state) {
    state->input_ready = false;
    state->input_registration_failed = false;
    state->input_ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!state->input_ready_event) {
        return false;
    }

    state->input_thread = CreateThread(
        nullptr,
        0,
        input_thread_proc,
        state,
        0,
        &state->input_thread_id
    );

    if (!state->input_thread) {
        CloseHandle(state->input_ready_event);
        state->input_ready_event = nullptr;
        return false;
    }

    DWORD wait_result = WaitForSingleObject(state->input_ready_event, kInputReadyTimeoutMs);
    CloseHandle(state->input_ready_event);
    state->input_ready_event = nullptr;

    return wait_result == WAIT_OBJECT_0 &&
        state->input_ready &&
        !state->input_registration_failed &&
        state->input_hwnd != nullptr;
}

void stop_input_thread(AppState* state) {
    if (!state) {
        return;
    }

    if (state->input_hwnd) {
        PostMessageW(state->input_hwnd, kInputShutdownMessage, 0, 0);
    }

    if (state->input_thread) {
        WaitForSingleObject(state->input_thread, kInputReadyTimeoutMs);
        CloseHandle(state->input_thread);
        state->input_thread = nullptr;
    }
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    AppState* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_NCCREATE: {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }

    case WM_CREATE: {
        if (!state) {
            return -1;
        }

        state->main_font = make_font(scaled_font_height(kMainFontPx, kMainTextScale), FW_BOLD);
        state->sub_font = make_font(scaled_font_height(kSubFontPx, kSubTextScale), FW_MEDIUM);
        state->hint_font = make_font(scaled_font_height(kHintFontPx, kHintTextScale), FW_MEDIUM);
        state->bg_brush = CreateSolidBrush(kBackgroundColor);

        if (timeBeginPeriod(1) == TIMERR_NOERROR) {
            state->timer_resolution_started = true;
        }

        SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        SetTimer(hwnd, kUiTimerId, kUiTimerMs, nullptr);
        return 0;
    }

    case WM_TIMER: {
        if (!state) {
            return 0;
        }

        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_KEYDOWN: {
        if (state && (wparam == 'R' || wparam == 'r')) {
            if (state->input_hwnd) {
                SendMessageW(state->input_hwnd, kInputResetMessage, 0, 0);
            }
            state->cached_live_cps = 0.0;
            state->last_live_cps_update_ms = -1.0;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        return 0;
    }

    case WM_ERASEBKGND: {
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);

        RECT client{};
        GetClientRect(hwnd, &client);

        int width = client.right - client.left;
        int height = client.bottom - client.top;

        HDC draw_dc = hdc;
        bool using_backbuffer = state && ensure_backbuffer(state, hdc, width, height);
        if (using_backbuffer) {
            draw_dc = state->backbuffer_dc;
        }

        FillRect(draw_dc, &client, state && state->bg_brush ? state->bg_brush : reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));

        RECT content = client;
        content.left += kPaddingLeft + kLayoutOffsetX;
        content.right -= kPaddingRight - kLayoutOffsetX;
        content.top += kPaddingTop + kLayoutOffsetY;
        content.bottom -= kPaddingBottom - kLayoutOffsetY;

        if (content.right < content.left) {
            content.right = content.left;
        }

        if (content.bottom < content.top) {
            content.bottom = content.top;
        }

        Snapshot snapshot{};
        if (state) {
            snapshot = get_snapshot(state, now_ms(state));
        }

        wchar_t cps_text[64]{};
        wchar_t peak_text[64]{};
        wchar_t total_text[64]{};
        wchar_t ms_text[64]{};
        const wchar_t* hint_text = L"Press R to reset";

        swprintf_s(cps_text, L"%.2f CPS", snapshot.instant_cps);
        swprintf_s(peak_text, L"Peak: %.2f", snapshot.peak_cps);
        swprintf_s(total_text, L"Total: %llu", snapshot.total_clicks);

        if (snapshot.ms_since_last_click >= 0.0) {
            swprintf_s(ms_text, L"Last: %.1f ms", snapshot.ms_since_last_click);
        }
        else {
            swprintf_s(ms_text, L"Last: N/A");
        }

        int main_h = state && state->main_font ? get_font_height(draw_dc, state->main_font) : kMainFontPx;
        int sub_h = state && state->sub_font ? get_font_height(draw_dc, state->sub_font) : kSubFontPx;
        int hint_h = state && state->hint_font ? get_font_height(draw_dc, state->hint_font) : kHintFontPx;

        int block_h = main_h + kMainToSubSpacingPx + sub_h + kSubLineSpacingPx + sub_h + kSubLineSpacingPx + sub_h;
        int available_h = content.bottom - content.top - hint_h - kHintBottomGapPx;

        if (available_h < block_h) {
            available_h = block_h;
        }

        int y = content.top + (available_h - block_h) / 2;

        if (state) {
            draw_text_centered(draw_dc, cps_text, y, state->main_font, kMainTextColor, content);
            y += main_h + kMainToSubSpacingPx;

            draw_text_centered(draw_dc, peak_text, y, state->sub_font, kSubTextColor, content);
            y += sub_h + kSubLineSpacingPx;

            draw_text_centered(draw_dc, total_text, y, state->sub_font, kSubTextColor, content);
            y += sub_h + kSubLineSpacingPx;

            draw_text_centered(draw_dc, ms_text, y, state->sub_font, kSubTextColor, content);

            int hint_y = content.bottom - hint_h - kHintBottomGapPx;
            draw_text_centered(draw_dc, hint_text, hint_y, state->hint_font, kHintTextColor, content);
        }

        if (using_backbuffer) {
            BitBlt(hdc, 0, 0, width, height, draw_dc, 0, 0, SRCCOPY);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY: {
        if (state) {
            stop_input_thread(state);

            if (state->main_font) {
                DeleteObject(state->main_font);
                state->main_font = nullptr;
            }

            if (state->sub_font) {
                DeleteObject(state->sub_font);
                state->sub_font = nullptr;
            }

            if (state->hint_font) {
                DeleteObject(state->hint_font);
                state->hint_font = nullptr;
            }

            if (state->bg_brush) {
                DeleteObject(state->bg_brush);
                state->bg_brush = nullptr;
            }

            release_backbuffer(state);

            if (state->timer_resolution_started) {
                timeEndPeriod(1);
                state->timer_resolution_started = false;
            }
        }

        KillTimer(hwnd, kUiTimerId);
        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int cmd_show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    auto state = std::make_unique<AppState>();
    state->instance = instance;
    QueryPerformanceFrequency(&state->qpc_frequency);

    if (!start_input_thread(state.get())) {
        stop_input_thread(state.get());
        return 1;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = instance;
    wc.lpfnWndProc = window_proc;
    wc.lpszClassName = kMainWindowClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;

    if (!RegisterClassExW(&wc)) {
        return 1;
    }

    RECT desired{ 0, 0, kDefaultWindowWidth, kDefaultWindowHeight };
    AdjustWindowRectEx(&desired, WS_OVERLAPPEDWINDOW, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"Raw CPS Tester",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        desired.right - desired.left,
        desired.bottom - desired.top,
        nullptr,
        nullptr,
        instance,
        state.get()
    );

    if (!hwnd) {
        stop_input_thread(state.get());
        return 1;
    }

    ShowWindow(hwnd, cmd_show);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return static_cast<int>(msg.wParam);
}
