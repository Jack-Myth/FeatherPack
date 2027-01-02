#pragma once

#include "BundleFormat.hpp"

#include <algorithm>
#include <string>
#include <string_view>

#if defined(_WIN32) && defined(FEATHERPACK_GUI)
#include <atomic>
#include <chrono>
#include <thread>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace FeatherPack {

struct SplashConfig {
    bool Enabled = false;
    std::string Title;
    bool ShowIcon = true;
    int DelayMs = 150;
};

inline SplashConfig ReadSplashConfig(const BundleView& View) {
    SplashConfig Config;
    for (const auto& Entry : View.Entries) {
        if (Entry.Kind != EntryKind::Metadata || Entry.Path != "splash") continue;
        auto Bytes = DecompressEntry(Entry);
        std::string_view Text(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
        std::size_t Pos = 0;
        while (Pos < Text.size()) {
            std::size_t End = Text.find('\n', Pos);
            if (End == std::string_view::npos) End = Text.size();
            auto Line = Text.substr(Pos, End - Pos);
            if (!Line.empty() && Line.back() == '\r') Line.remove_suffix(1);
            Pos = (End < Text.size()) ? End + 1 : Text.size();

            std::size_t Eq = Line.find('=');
            if (Eq == std::string_view::npos) continue;
            auto Key = Line.substr(0, Eq);
            auto Val = Line.substr(Eq + 1);
            if (Key == "enabled") Config.Enabled = (Val == "1" || Val == "true");
            else if (Key == "title") Config.Title = std::string(Val);
            else if (Key == "showIcon") Config.ShowIcon = (Val == "1" || Val == "true");
            else if (Key == "delayMs") {
                try { Config.DelayMs = std::max(0, std::stoi(std::string(Val))); } catch (...) {}
            }
        }
        break;
    }
    return Config;
}

#if defined(_WIN32) && defined(FEATHERPACK_GUI)

class SplashScope final {
public:
    explicit SplashScope(const SplashConfig& Config) {
        if (!Config.Enabled) return;
        Thread = std::thread([this, Config]() { RunUi(Config); });
    }

    ~SplashScope() { Close(); }
    SplashScope(const SplashScope&) = delete;
    SplashScope& operator=(const SplashScope&) = delete;

    void Close() {
        StopRequested.store(true, std::memory_order_relaxed);
        if (HWND W = Hwnd.load(std::memory_order_acquire)) {
            PostMessageW(W, WM_CLOSE, 0, 0);
        }
        if (Thread.joinable()) Thread.join();
    }

private:
    struct State {
        SplashScope* Owner = nullptr;
        std::wstring Title;
        int DelayMs = 150;
        int Dpi = 96;
        bool Shown = false;
        DWORD SelfPid = 0;
        std::chrono::steady_clock::time_point StartTime;
        HICON Icon = nullptr;
        HFONT Font = nullptr;
    };

    static constexpr UINT_PTR kTimerId = 1;
    static int Scale(int Px, int Dpi) { return MulDiv(Px, Dpi, 96); }

    static std::wstring Utf8ToWide(std::string_view S) {
        if (S.empty()) return {};
        int Needed = MultiByteToWideChar(CP_UTF8, 0, S.data(), static_cast<int>(S.size()), nullptr, 0);
        if (Needed <= 0) return {};
        std::wstring Out(static_cast<std::size_t>(Needed), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, S.data(), static_cast<int>(S.size()), Out.data(), Needed);
        return Out;
    }

    static bool HasOtherVisibleAppWindow(HWND SplashHwnd, DWORD SelfPid) {
        struct Probe {
            HWND Splash;
            DWORD Pid;
            bool Found = false;
        } Data{SplashHwnd, SelfPid};

        EnumWindows([](HWND W, LPARAM LParam) -> BOOL {
            auto* P = reinterpret_cast<Probe*>(LParam);
            if (W == P->Splash || !IsWindowVisible(W)) return TRUE;
            DWORD Pid = 0;
            GetWindowThreadProcessId(W, &Pid);
            if (Pid != P->Pid) return TRUE;
            RECT R{};
            if (!GetWindowRect(W, &R) || (R.right - R.left) < 32 || (R.bottom - R.top) < 32) return TRUE;
            P->Found = true;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&Data));
        return Data.Found;
    }

    static void Paint(HWND W, const State& S) {
        PAINTSTRUCT Ps;
        HDC ScreenDc = BeginPaint(W, &Ps);
        RECT Rc{};
        GetClientRect(W, &Rc);
        const int Width = Rc.right - Rc.left;
        const int Height = Rc.bottom - Rc.top;

        HDC MemDc = CreateCompatibleDC(ScreenDc);
        HBITMAP Bmp = CreateCompatibleBitmap(ScreenDc, Width, Height);
        HGDIOBJ OldBmp = SelectObject(MemDc, Bmp);

        HBRUSH Bg = CreateSolidBrush(RGB(24, 28, 38));
        FillRect(MemDc, &Rc, Bg);
        DeleteObject(Bg);

        HPEN Border = CreatePen(PS_SOLID, 1, RGB(60, 68, 90));
        HGDIOBJ OldPen = SelectObject(MemDc, Border);
        HGDIOBJ OldBrush = SelectObject(MemDc, GetStockObject(HOLLOW_BRUSH));
        Rectangle(MemDc, 0, 0, Width, Height);
        SelectObject(MemDc, OldBrush);
        SelectObject(MemDc, OldPen);
        DeleteObject(Border);

        const int PadX = Scale(22, S.Dpi);
        const int PadTop = Scale(18, S.Dpi);
        const int IconSz = Scale(36, S.Dpi);
        const bool HasIcon = (S.Icon != nullptr);
        const bool HasText = !S.Title.empty();

        if (HasIcon && HasText) {
            DrawIconEx(MemDc, PadX, PadTop, S.Icon, IconSz, IconSz, 0, nullptr, DI_NORMAL);
            SetBkMode(MemDc, TRANSPARENT);
            HGDIOBJ OldFont = SelectObject(MemDc, S.Font);
            SetTextColor(MemDc, RGB(238, 242, 248));
            RECT TitleRc{PadX + IconSz + Scale(14, S.Dpi), PadTop, Width - PadX, PadTop + IconSz};
            DrawTextW(MemDc, S.Title.c_str(), -1, &TitleRc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(MemDc, OldFont);
        } else if (HasIcon) {
            DrawIconEx(MemDc, (Width - IconSz) / 2, PadTop, S.Icon, IconSz, IconSz, 0, nullptr, DI_NORMAL);
        } else if (HasText) {
            SetBkMode(MemDc, TRANSPARENT);
            HGDIOBJ OldFont = SelectObject(MemDc, S.Font);
            SetTextColor(MemDc, RGB(238, 242, 248));
            RECT TitleRc{PadX, PadTop, Width - PadX, PadTop + Scale(26, S.Dpi)};
            DrawTextW(MemDc, S.Title.c_str(), -1, &TitleRc,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(MemDc, OldFont);
        }

        const int BarH = Scale(6, S.Dpi);
        const int BarTop = (HasIcon || HasText) ? (Height - Scale(22, S.Dpi)) : ((Height - BarH) / 2);
        const int BarLeft = PadX;
        const int BarRight = Width - PadX;
        const int BarW = std::max(1, BarRight - BarLeft);

        HPEN NullPen = CreatePen(PS_NULL, 0, 0);
        HBRUSH Track = CreateSolidBrush(RGB(44, 50, 68));
        OldPen = SelectObject(MemDc, NullPen);
        OldBrush = SelectObject(MemDc, Track);
        RoundRect(MemDc, BarLeft, BarTop, BarRight, BarTop + BarH, BarH, BarH);
        SelectObject(MemDc, OldBrush);
        DeleteObject(Track);

        double Sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - S.StartTime).count();
        double Phase = Sec * 0.85;
        Phase = Phase - static_cast<long long>(Phase);
        const int SegW = std::max(BarH * 2, static_cast<int>(BarW * 0.34));
        const int SegLeft = BarLeft + static_cast<int>((BarW + SegW) * Phase) - SegW;
        const int ClippedL = std::max(BarLeft, SegLeft);
        const int ClippedR = std::min(BarRight, SegLeft + SegW);
        if (ClippedR > ClippedL) {
            HBRUSH Accent = CreateSolidBrush(RGB(88, 166, 255));
            OldBrush = SelectObject(MemDc, Accent);
            RoundRect(MemDc, ClippedL, BarTop, ClippedR, BarTop + BarH, BarH, BarH);
            SelectObject(MemDc, OldBrush);
            DeleteObject(Accent);
        }
        SelectObject(MemDc, OldPen);
        DeleteObject(NullPen);

        BitBlt(ScreenDc, 0, 0, Width, Height, MemDc, 0, 0, SRCCOPY);
        SelectObject(MemDc, OldBmp);
        DeleteObject(Bmp);
        DeleteDC(MemDc);
        EndPaint(W, &Ps);
    }

    static LRESULT CALLBACK WndProc(HWND W, UINT Msg, WPARAM WParam, LPARAM LParam) {
        auto* S = reinterpret_cast<State*>(GetWindowLongPtrW(W, GWLP_USERDATA));
        switch (Msg) {
        case WM_NCCREATE: {
            auto* Cs = reinterpret_cast<CREATESTRUCTW*>(LParam);
            SetWindowLongPtrW(W, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(Cs->lpCreateParams));
            return TRUE;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            if (S) { Paint(W, *S); return 0; }
            break;
        case WM_TIMER:
            if (WParam == kTimerId && S) {
                if (S->Owner->StopRequested.load(std::memory_order_relaxed) ||
                    HasOtherVisibleAppWindow(W, S->SelfPid)) {
                    KillTimer(W, kTimerId);
                    DestroyWindow(W);
                    return 0;
                }
                if (!S->Shown) {
                    auto Elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - S->StartTime).count();
                    if (Elapsed >= S->DelayMs) {
                        S->Shown = true;
                        ShowWindow(W, SW_SHOW);
                        UpdateWindow(W);
                    }
                } else {
                    InvalidateRect(W, nullptr, FALSE);
                }
                return 0;
            }
            break;
        case WM_CLOSE:
            KillTimer(W, kTimerId);
            DestroyWindow(W);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(W, Msg, WParam, LParam);
    }

    void RunUi(const SplashConfig& Config) {
        HINSTANCE HInst = GetModuleHandleW(nullptr);
        const wchar_t* ClassName = L"FeatherPackSplashWindow";

        WNDCLASSEXW Wc{};
        Wc.cbSize = sizeof(Wc);
        Wc.style = CS_HREDRAW | CS_VREDRAW;
        Wc.lpfnWndProc = WndProc;
        Wc.hInstance = HInst;
        Wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32650)); // IDC_APPSTARTING
        Wc.lpszClassName = ClassName;
        if (!RegisterClassExW(&Wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

        int Dpi = 96;
        if (HDC Dc = GetDC(nullptr)) {
            Dpi = GetDeviceCaps(Dc, LOGPIXELSX);
            ReleaseDC(nullptr, Dc);
        }
        State S;
        S.Owner = this;
        S.Title = Utf8ToWide(Config.Title);
        S.DelayMs = Config.DelayMs;
        S.Dpi = Dpi;
        S.SelfPid = GetCurrentProcessId();
        S.StartTime = std::chrono::steady_clock::now();
        if (Config.ShowIcon) {
            S.Icon = static_cast<HICON>(LoadImageW(HInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                   Scale(36, Dpi), Scale(36, Dpi), LR_DEFAULTCOLOR));
        }
        if (!S.Title.empty()) {
            S.Font = CreateFontW(-Scale(14, Dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        }

        const bool HasIcon = (S.Icon != nullptr);
        const bool HasText = !S.Title.empty();
        int LogicalW = 380;
        int LogicalH = 94;
        if (HasIcon && !HasText) {
            LogicalW = 280;
            LogicalH = 94;
        } else if (!HasIcon && HasText) {
            LogicalW = 360;
            LogicalH = 82;
        } else if (!HasIcon && !HasText) {
            LogicalW = 300;
            LogicalH = 44;
        }
        const int WinW = Scale(LogicalW, Dpi);
        const int WinH = Scale(LogicalH, Dpi);
        RECT Work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &Work, 0);
        const int PosX = Work.left + ((Work.right - Work.left) - WinW) / 2;
        const int PosY = Work.top + ((Work.bottom - Work.top) - WinH) / 2;

        HWND W = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, ClassName, S.Title.c_str(),
                                 WS_POPUP, PosX, PosY, WinW, WinH, nullptr, nullptr, HInst, &S);
        if (W) {
            if (HMODULE Dwm = LoadLibraryW(L"dwmapi.dll")) {
                using DwmSetAttrFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
                if (auto Fn = reinterpret_cast<DwmSetAttrFn>(GetProcAddress(Dwm, "DwmSetWindowAttribute"))) {
                    DWORD RoundPref = 2; // DWMWCP_ROUND
                    Fn(W, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &RoundPref, sizeof(RoundPref));
                }
                FreeLibrary(Dwm);
            }
            Hwnd.store(W, std::memory_order_release);
            if (StopRequested.load(std::memory_order_relaxed)) {
                DestroyWindow(W);
            } else {
                if (Config.DelayMs <= 0) {
                    S.Shown = true;
                    ShowWindow(W, SW_SHOW);
                    UpdateWindow(W);
                }
                SetTimer(W, kTimerId, 16, nullptr);
            }
            MSG Msg{};
            while (GetMessageW(&Msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&Msg);
                DispatchMessageW(&Msg);
            }
            Hwnd.store(nullptr, std::memory_order_release);
        }

        if (S.Icon) DestroyIcon(S.Icon);
        if (S.Font) DeleteObject(S.Font);
        UnregisterClassW(ClassName, HInst);
    }

    std::atomic<bool> StopRequested{false};
    std::atomic<HWND> Hwnd{nullptr};
    std::thread Thread;
};

#else

class SplashScope final {
public:
    explicit SplashScope(const SplashConfig&) {}
};

#endif

} // namespace FeatherPack
