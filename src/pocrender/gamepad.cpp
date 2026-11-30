// Xbox controller (XInput) as mouse and keyboard. The games are mouse driven
// everywhere, so the pad steers the system cursor and clicks:
//   left stick / d-pad   move the cursor (d-pad slowly, for fine aiming)
//   right trigger        faster cursor
//   A / B                left / right mouse button
//   LB / RB, right stick mouse wheel
//   Start                Enter          Back (View)   Escape
// Polled at ~250 Hz on its own thread, only while the game window is active.
#include "pocrender.h"
#include <xinput.h>
#include <math.h>
#include <algorithm>

namespace pad {

typedef DWORD(WINAPI* PFN_GetState)(DWORD, XINPUT_STATE*);
static PFN_GetState g_getState;
static HWND g_hwnd;
static float g_scale = 1;                        // screen pixels per game pixel

static void Mouse(DWORD flags, int data = 0)
{
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = flags;
    in.mi.mouseData = (DWORD)data;
    SendInput(1, &in, sizeof(in));
}

static void Key(WORD vk, bool down)
{
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(in));
}

static float Axis(SHORT v, float dead)
{
    float f = v / 32767.0f;
    float m = fabsf(f);
    if (m < dead) return 0;
    m = (std::min(m, 1.0f) - dead) / (1 - dead);
    return (f < 0 ? -1 : 1) * m * m;   // quadratic: precise near the centre
}

static DWORD WINAPI Thread(void*)
{
    WORD prev = 0;
    float fx = 0, fy = 0, wheel = 0;
    DWORD lastTick = GetTickCount();
    for (;;) {
        Sleep(4);
        DWORD now = GetTickCount();
        float dt = std::min(0.05f, (now - lastTick) / 1000.0f);
        lastTick = now;
        XINPUT_STATE st;
        DWORD pad = 0;
        for (; pad < 4; pad++)
            if (g_getState(pad, &st) == ERROR_SUCCESS) break;
        if (pad == 4 || !g_hwnd || GetForegroundWindow() != g_hwnd) {
            Sleep(pad == 4 ? 500 : 50);   // nothing connected / game not active
            prev = 0;
            continue;
        }
        const XINPUT_GAMEPAD& g = st.Gamepad;
        WORD b = g.wButtons;

        // Cursor speed in game pixels per second (the 800x600 picture).
        float boost = 1.0f + 1.5f * (g.bRightTrigger / 255.0f);
        float vx = Axis(g.sThumbLX, 0.22f) * 700 * boost, vy = -Axis(g.sThumbLY, 0.22f) * 700 * boost;
        if (b & XINPUT_GAMEPAD_DPAD_LEFT) vx -= 120;
        if (b & XINPUT_GAMEPAD_DPAD_RIGHT) vx += 120;
        if (b & XINPUT_GAMEPAD_DPAD_UP) vy -= 120;
        if (b & XINPUT_GAMEPAD_DPAD_DOWN) vy += 120;
        if (vx || vy) {
            POINT p;
            GetCursorPos(&p);
            fx += vx * dt * g_scale;
            fy += vy * dt * g_scale;
            int ix = (int)fx, iy = (int)fy;
            fx -= ix; fy -= iy;
            if (ix || iy) SetCursorPos(p.x + ix, p.y + iy);
        } else {
            fx = fy = 0;
        }

        auto edge = [&](WORD mask, DWORD down, DWORD up) {
            if ((b & mask) && !(prev & mask)) Mouse(down);
            if (!(b & mask) && (prev & mask)) Mouse(up);
        };
        edge(XINPUT_GAMEPAD_A, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP);
        edge(XINPUT_GAMEPAD_B, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP);
        auto key = [&](WORD mask, WORD vk) {
            if ((b & mask) && !(prev & mask)) Key(vk, true);
            if (!(b & mask) && (prev & mask)) Key(vk, false);
        };
        key(XINPUT_GAMEPAD_START, VK_RETURN);
        key(XINPUT_GAMEPAD_BACK, VK_ESCAPE);
        if ((b & XINPUT_GAMEPAD_LEFT_SHOULDER) && !(prev & XINPUT_GAMEPAD_LEFT_SHOULDER)) Mouse(MOUSEEVENTF_WHEEL, WHEEL_DELTA);
        if ((b & XINPUT_GAMEPAD_RIGHT_SHOULDER) && !(prev & XINPUT_GAMEPAD_RIGHT_SHOULDER)) Mouse(MOUSEEVENTF_WHEEL, -WHEEL_DELTA);
        wheel += Axis(g.sThumbRY, 0.3f) * 8 * dt;   // notches per second at full tilt
        if (fabsf(wheel) >= 1) {
            int n = (int)wheel;
            Mouse(MOUSEEVENTF_WHEEL, n * WHEEL_DELTA);
            wheel -= n;
        }
        prev = b;
    }
}

void Start()
{
    HMODULE m = LoadLibraryW(L"xinput1_4.dll");
    if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
    g_getState = m ? (PFN_GetState)GetProcAddress(m, "XInputGetState") : nullptr;
    if (!g_getState) { logf("gamepad: no XInput"); return; }
    CloseHandle(CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr));
    logf("gamepad: XInput ready");
}

void SetWindow(HWND hwnd, float screenPerGamePixel)
{
    g_scale = screenPerGamePixel;
    g_hwnd = hwnd;
}

} // namespace pad
