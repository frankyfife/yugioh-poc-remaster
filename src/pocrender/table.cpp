// 3D duel board. In a duel the screen is split: the detail panel with the
// phase buttons (game x 0..X0, see SetGame) sits flat at the left edge of the
// screen, and the board (game x X0..800, the field mat) uses the rest of the
// width as a plane in 3D, tilted away from the viewer by `table_tilt` degrees
// and seen by a camera with a vertical field of view of `table_fov` degrees
// (Alt + drag and Alt + wheel change both while playing).
// Duel = a 570x600 field mat (`*/duel/field/fie_*.bmp`, a unique size) at
// (230, 0). Pictures across the board's edge (titles like "Duell beginnen",
// coin toss, rewards), large ones over the field (dialogs, lists, character
// cut-ins) and many pixels no known picture explains (gpu.cpp counts them)
// belong to the whole 4:3 picture: while one is shown, the normal 4:3 view
// is shown (at once; back to 3D it glides).
// Both views are a rectangle for the panel and a quadrilateral for the
// board; in between, their corners are blended and the board is drawn with
// the homography of its current quadrilateral (gpu.cpp, PSComposite). The
// mouse goes through the same maps.
#include "pocrender.h"
#include <math.h>
#include <algorithm>
#include <string.h>

namespace table {

float X0 = 248;
// Narrower pictures across the edge are buttons or cards next to it.
static const int MIN_BANNER = 120;

// The phase buttons end at x 247 in Yugi; in Joey they reach 261 and the
// deck on the board starts at 259, the edge goes between the two.
void SetGame(const char* engine)
{
    X0 = !strcmp(engine, "joey") ? 258.0f : 248.0f;
}

static float g_amount;          // 0 normal 4:3 view .. 1 split 3D view, eased per frame
static Layout g_layout;         // current mapping (screen pixels)
static bool g_duel;             // a duel is on screen (Alt + mouse adjusts the board)
static int g_alphaOverlay;      // frames left in which a big alpha picture counts as shown
static int g_alphaRect[4];
static bool g_overlay;          // something of the whole 4:3 picture is on: back to 4:3
static bool g_onHand;           // the cursor is on one of the player's whole hand cards
static float g_cur[4];          // ... engine cursor x, y; screen cursor x, y
static float g_curScale;        // ... screen pixels per engine pixel of that card
static int g_coverHold;         // frames left in which unexplained pixels count as an overlay
// Pixels no known picture explains (effects, cut-ins drawn by other means):
// this many on the board, or across its left edge, make an overlay.
static const int COVER_BOARD = 45000, COVER_SEAM = 2500;
static std::vector<HandCard> g_hand;
// Room the split view leaves above and below the board for the hand cards.
static const float HAND_TOP = 0.06f, HAND_BOTTOM = 0.14f;

static bool IsFieldMat(const Layer& l)
{
    return l.atom && l.atom->w == 570 && l.atom->h == 600 && fabsf(l.dx - 230) < 1 && l.dy == 0;
}

static bool OverField(const Layer& l)
{
    if (!l.atom || l.clip[2] <= X0 + 2) return false;
    if (l.clip[0] < X0 - 2 && l.clip[2] - l.clip[0] >= MIN_BANNER) return true;
    if (!l.atom->hd || (long)l.atom->w * l.atom->h < 60000) return false;
    const std::wstring& p = l.atom->hd->path;
    return p.find(L"\\field\\") == std::wstring::npos && p.find(L"/field/") == std::wstring::npos;
}

// Homography of the unit square onto the quadrilateral p (clockwise from the
// top left), row-major 3x3 (Heckbert).
static void SquareToQuad(const float p[4][2], float m[9])
{
    float sx = p[0][0] - p[1][0] + p[2][0] - p[3][0], sy = p[0][1] - p[1][1] + p[2][1] - p[3][1];
    float g = 0, h = 0;
    if (fabsf(sx) > 1e-6f || fabsf(sy) > 1e-6f) {
        float dx1 = p[1][0] - p[2][0], dx2 = p[3][0] - p[2][0], dy1 = p[1][1] - p[2][1], dy2 = p[3][1] - p[2][1];
        float den = dx1 * dy2 - dx2 * dy1;
        g = (sx * dy2 - dx2 * sy) / den;
        h = (dx1 * sy - sx * dy1) / den;
    }
    m[0] = p[1][0] - p[0][0] + g * p[1][0]; m[1] = p[3][0] - p[0][0] + h * p[3][0]; m[2] = p[0][0];
    m[3] = p[1][1] - p[0][1] + g * p[1][1]; m[4] = p[3][1] - p[0][1] + h * p[3][1]; m[5] = p[0][1];
    m[6] = g; m[7] = h; m[8] = 1;
}

static void Invert(const float m[9], float r[9])
{
    float a = m[4] * m[8] - m[5] * m[7], b = m[5] * m[6] - m[3] * m[8], c = m[3] * m[7] - m[4] * m[6];
    float det = m[0] * a + m[1] * b + m[2] * c;
    float i = fabsf(det) > 1e-12f ? 1 / det : 0;
    r[0] = a * i; r[1] = (m[2] * m[7] - m[1] * m[8]) * i; r[2] = (m[1] * m[5] - m[2] * m[4]) * i;
    r[3] = b * i; r[4] = (m[0] * m[8] - m[2] * m[6]) * i; r[5] = (m[2] * m[3] - m[0] * m[5]) * i;
    r[6] = c * i; r[7] = (m[1] * m[6] - m[0] * m[7]) * i; r[8] = (m[0] * m[4] - m[1] * m[3]) * i;
}

static void Apply(const float m[9], float& x, float& y)
{
    float w = m[6] * x + m[7] * y + m[8];
    float nx = (m[0] * x + m[1] * y + m[2]) / w, ny = (m[3] * x + m[4] * y + m[5]) / w;
    x = nx; y = ny;
}

// Split view: the board plane (game rows y0..y1), hinged at its near edge,
// tilted back and projected by a camera at the height of its middle that sees
// the flat board with the field of view; fitted into the region and scaled by
// table_board_scale. Also gives the board's front face: the glass plate is
// table_depth game pixels thick, its front shows below the near edge.
static void SplitCorners(float rx0, float rx1, float ry0, float ry1, float bh, float top[4][2], float front[4][2])
{
    const float rad = 3.14159265f / 180;
    float tilt = g_set.tableTilt * rad, fov = g_set.tableFov * rad;
    float bw = X1 - X0;
    float dist = bh / 2 / tanf(fov / 2), depth = (float)g_set.tableDepth;
    // (x, up from the near edge, below the surface) -> picture plane
    auto project = [&](float x, float up, float below, float out[2]) {
        float y = up * cosf(tilt) - below * sinf(tilt), z = dist + up * sinf(tilt) + below * cosf(tilt);
        out[0] = x / z;
        out[1] = -(y - bh / 2) / z;
    };
    const float uv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f };
    for (int i = 0; i < 4; i++) {
        project((uv[i][0] - 0.5f) * bw, (1 - uv[i][1]) * bh, 0, top[i]);
        for (int a = 0; a < 2; a++) { lo[a] = fminf(lo[a], top[i][a]); hi[a] = fmaxf(hi[a], top[i][a]); }
    }
    // Front face: the near edge on top, the same edge "depth" lower below,
    // straight down on the screen at the near edge's scale (seen in true
    // perspective it would vanish: at tilt = fov / 2 the camera looks along it).
    float nearScale = (top[2][0] - top[3][0]) / bw;
    for (int i = 0; i < 2; i++) {
        const float* e = top[i ? 2 : 3];
        front[i][0] = e[0]; front[i][1] = e[1];
        front[3 - i][0] = e[0]; front[3 - i][1] = e[1] + depth * nearScale;
    }
    hi[1] = fmaxf(hi[1], fmaxf(front[2][1], front[3][1]));
    float margin = 0.02f, rw = rx1 - rx0, rh = ry1 - ry0;
    float s = fminf(rw * (1 - 2 * margin) / (hi[0] - lo[0]), rh * (1 - 2 * margin) / (hi[1] - lo[1]));
    s *= g_set.tableBoardScale / 100.0f;
    float cx = (rx0 + rx1) / 2, cy = (ry0 + ry1) / 2;
    for (int i = 0; i < 4; i++)
        for (int a = 0; a < 2; a++) {
            float c = a ? cy : cx, mid = (lo[a] + hi[a]) / 2;
            top[i][a] = c + (top[i][a] - mid) * s;
            front[i][a] = c + (front[i][a] - mid) * s;
        }
}

static void Build()
{
    float vx, vy, vw, vh, cw, ch;
    gpu::Viewport(vx, vy, vw, vh);
    gpu::ClientSize(cw, ch);
    float t = g_amount * g_amount * (3 - 2 * g_amount);   // smoothstep
    Layout& L = g_layout;
    L.active = t > 0 && !g_set.stretch;
    L.amount = t;
    L.scale = vw / g_gameW;
    bool hand = g_set.tableHand;
    L.y0 = hand ? HAND_OPP_END : 0;
    L.y1 = hand ? HAND_OWN_START : (float)g_gameH;
    // Panel: from its place in the 4:3 picture to the left edge.
    L.panel[0] = floorf(vx * (1 - t) + 0.5f);
    L.panel[1] = vy;
    // Board: 4:3 placement -> 3D view in the rest of the screen.
    float flat[4][2] = { { vx + X0 * L.scale, vy + L.y0 * L.scale }, { vx + vw, vy + L.y0 * L.scale },
                         { vx + vw, vy + L.y1 * L.scale }, { vx + X0 * L.scale, vy + L.y1 * L.scale } };
    float split[4][2], front[4][2];
    SplitCorners(X0 * L.scale, cw, hand ? ch * HAND_TOP : 0, hand ? ch * (1 - HAND_BOTTOM) : ch, L.y1 - L.y0, split, front);
    float q[4][2];
    for (int i = 0; i < 4; i++)
        for (int a = 0; a < 2; a++) q[i][a] = flat[i][a] + (split[i][a] - flat[i][a]) * t;
    SquareToQuad(q, L.toScreen);
    Invert(L.toScreen, L.toBoard);
    // Positive w on the board (the shader treats w <= 0 as beyond the horizon).
    float cx = (q[0][0] + q[2][0]) / 2, cy = (q[0][1] + q[2][1]) / 2;
    if (L.toBoard[6] * cx + L.toBoard[7] * cy + L.toBoard[8] < 0)
        for (float& v : L.toBoard) v = -v;
    // Front face below the near edge as drawn now, growing with the change.
    L.front = g_set.tableDepth > 0 && front[3][1] - front[0][1] > 1;
    if (L.front) {
        float f[4][2] = { { q[3][0], q[3][1] }, { q[2][0], q[2][1] },
                          { q[2][0] + (front[2][0] - front[1][0]) * t, q[2][1] + (front[2][1] - front[1][1]) * t },
                          { q[3][0] + (front[3][0] - front[0][0]) * t, q[3][1] + (front[3][1] - front[0][1]) * t } };
        float m[9];
        SquareToQuad(f, m);
        Invert(m, L.toFront);
        float fx = (f[0][0] + f[2][0]) / 2, fy = (f[0][1] + f[2][1]) / 2;
        if (L.toFront[6] * fx + L.toFront[7] * fy + L.toFront[8] < 0)
            for (float& v : L.toFront) v = -v;
    }
    L.strip = L.active && hand && !g_overlay;
    L.bubble = L.strip && g_onHand && t >= 1;
    for (int i = 0; i < 4; i++) L.handCursor[i] = g_cur[i];
    L.handCursor[4] = g_curScale;
}

// Pictures that are no layers: big alpha pictures (cut-ins, YGA effects) and
// any blit across the board's edge (main.cpp). Across the edge or covering
// much of the board.
void NoteOverlay(int x, int y, int w, int h)
{
    int x1 = std::max(x, (int)X0), x2 = std::min(x + w, (int)X1);
    if (!(x < X0 - 2 && x + w > X0 + 2 && w >= MIN_BANNER) && (long)std::max(0, x2 - x1) * h < 60000) return;
    g_alphaOverlay = 12;  // hold the 4:3 view a little, banners come in bursts
    g_alphaRect[0] = x; g_alphaRect[1] = y; g_alphaRect[2] = x + w; g_alphaRect[3] = y + h;
}

// Engine position on the board -> screen.
static void Project(float x, float y, float& sx, float& sy)
{
    sx = (x - X0) / (X1 - X0); sy = (y - g_layout.y0) / (g_layout.y1 - g_layout.y0);
    Apply(g_layout.toScreen, sx, sy);
}

// Hand cards are 100x145 card pictures, the player's at y 528 (raised when
// chosen), the opponent's backs at y -72; only their edge strip is on screen.
static void FindHand(const std::vector<Layer>& screen)
{
    g_hand.clear();
    if (!g_layout.active || !g_set.tableHand) return;
    float cw, ch;
    gpu::ClientSize(cw, ch);
    for (const Layer& l : screen) {
        if (!l.atom || !l.atom->hd || l.atom->w != 100 || l.atom->h != 145 || l.dx + 100 <= X0) continue;
        bool opp = l.dy <= -40;
        if (!opp && l.dy < 400) continue;   // raised up to 128 px when chosen
        HandCard c{ l.atom, l.dx, l.dy, { l.clip[0], l.clip[1], l.clip[2], l.clip[3] }, opp };
        float x0, y0, x1, y1;
        float edge = opp ? g_layout.y0 : g_layout.y1;
        Project(l.dx, edge, x0, y0);
        Project(l.dx + 100, edge, x1, y1);
        float w = (x1 - x0) * (opp ? 1.0f : 1.3f * g_set.tableHandScale / 100), h = w * 1.45f, cx = (x0 + x1) / 2;
        float bottom;
        if (opp) {
            bottom = y0 + h * 0.15f;
        } else {
            float raise = std::max(0.0f, 528 - l.dy) * w / 100 * 1.2f;
            bottom = ch * 0.985f - raise;
        }
        c.rect[0] = cx - w / 2; c.rect[1] = bottom - h; c.rect[2] = cx + w / 2; c.rect[3] = bottom;
        g_hand.push_back(c);
    }
    // The player's cards lie in even places in their order (the engine
    // spreads its strip apart around the card under the mouse; following
    // that, another card would come under the mouse and the row would jump),
    // and end left of the card counters of the deck and graveyard (small
    // digits at the right of the board's near half).
    std::vector<HandCard*> own;
    bool raised = false;
    for (HandCard& c : g_hand)
        if (!c.opponent) { own.push_back(&c); raised |= c.dy < 527; }
    if (own.empty()) return;
    std::sort(own.begin(), own.end(), [](const HandCard* a, const HandCard* b) { return a->dx < b->dx; });
    size_t n = own.size();
    float w = own[0]->rect[2] - own[0]->rect[0];
    // where the row is centred: the engine's own row while no card is raised,
    // kept in engine pixels (the view may change while a card is raised)
    static float centreX = 0;
    static size_t centreN = 0;
    if (!raised || centreN != n) {
        float sum = 0;
        for (const HandCard* c : own) sum += c->dx + 50;
        centreX = sum / n;
        centreN = n;
    }
    float centre, t;
    Project(centreX, g_layout.y1, centre, t);
    // the counters' place in engine pixels, as seen now; while a raised card
    // of the engine hides them (and for a moment otherwise) the last one
    static float counterX = 1e9f, counterY = 0;
    static int hold = 0;
    float fx = 1e9f, fy = 0;
    for (const Layer& l : screen)
        if (l.atom && l.atom->hd && l.dy > (g_layout.y0 + g_layout.y1) / 2 && l.dx > (X0 + X1) / 2 &&
            l.atom->hd->path.find(L"duel_fonts") != std::wstring::npos && l.clip[0] < fx) {
            fx = (float)l.clip[0];
            fy = (float)l.clip[1];
        }
    if (fx < 1e8f) { counterX = fx; counterY = fy; hold = 90; }
    else if (!g_duel || (!raised && --hold <= 0)) counterX = 1e9f;
    float lb, rb;
    Project(X0, g_layout.y1, lb, t);
    Project(X1, g_layout.y1, rb, t);
    rb += w * 0.3f;
    if (counterX < 1e8f) {
        float cl;
        Project(counterX, counterY, cl, t);
        rb = std::min(rb, cl - w * 0.04f);
    }
    float step = n > 1 ? std::min(w * 0.92f, std::max(0.0f, (rb - lb - w) / (n - 1))) : 0;
    float width = step * (n - 1) + w;
    float start = std::max(lb, std::min(centre - width / 2, rb - width));
    for (size_t k = 0; k < n; k++) {
        own[k]->rect[0] = start + step * k;
        own[k]->rect[2] = own[k]->rect[0] + w;
    }
}

const std::vector<HandCard>& Hand() { return g_hand; }

// The engine's hand cards at the board's edges (100x145) and the frame around
// the chosen one (108x153).
bool IsHandLayer(const Layer& l)
{
    if (!l.atom || l.dx + l.atom->w <= X0) return false;
    if (l.atom->w == 100 && l.atom->h == 145) return l.dy >= 400 || l.dy <= -40;
    if (l.atom->w == 108 && l.atom->h == 153) return l.dy >= 396 || l.dy <= -44;
    return false;
}

void Update(const std::vector<Layer>& screen, int uncoveredBoard, int uncoveredSeam)
{
    bool mat = false, overlay = false;
    const Layer* why = nullptr;
    const wchar_t* reason = L"";
    for (const Layer& l : screen)
        if (IsFieldMat(l)) mat = true;
    bool duel = mat;
    if (duel)
        for (const Layer& l : screen)
            if (!IsFieldMat(l) && OverField(l)) { overlay = true; why = &l; break; }
    static Layer alpha;
    if (duel && !overlay && g_alphaOverlay > 0) {
        overlay = true;
        alpha = Layer{};
        memcpy(alpha.clip, g_alphaRect, sizeof alpha.clip);
        why = &alpha;
    }
    if (g_alphaOverlay > 0) g_alphaOverlay--;
    if (duel && (uncoveredBoard >= COVER_BOARD || uncoveredSeam >= COVER_SEAM)) g_coverHold = 12;
    if (duel && !overlay && g_coverHold > 0) { overlay = true; reason = L"unexplained pixels"; }
    if (g_coverHold > 0) g_coverHold--;
    static int state = -1, frames;   // debug log of the changes (0 no duel, 1 3D, 2 overlay), twice a second in a duel
    int now = !duel ? 0 : overlay ? 2 : 1;
    if (g_set.debug && (now != state || (duel && ++frames % 15 == 0))) {
        logf("table: %s%ls%ls (%d,%d-%d,%d) uncovered board %d seam %d", now == 0 ? "no duel" : now == 1 ? "3D board" : "overlay ",
             why && why->atom && why->atom->hd ? why->atom->hd->path.c_str() : why ? L"blit" : L"", reason,
             why ? why->clip[0] : 0, why ? why->clip[1] : 0, why ? why->clip[2] : 0, why ? why->clip[3] : 0,
             uncoveredBoard, uncoveredSeam);
        state = now;
    }
    g_duel = duel;
    static int age = -1;
    age = !overlay ? -1 : age >= 0 ? age + 1 : g_amount > 0.99f ? 0 : -1;
    g_layout.overlayAge = age;
    g_overlay = overlay;
    float target = g_set.table3d && duel && !overlay ? 1.0f : 0.0f;
    // About a third of a second into 3D at 30 frames per second. For an
    // overlay at once back to 4:3, so it never lies torn on the tilted board.
    g_amount = target > g_amount ? fminf(target, g_amount + 0.1f) : overlay ? 0.0f : fmaxf(target, g_amount - 0.1f);
    Build();
    FindHand(screen);
}

const Layout& Current() { return g_layout; }

bool ClientToGame(float& x, float& y)
{
    const Layout& L = g_layout;
    g_onHand = false;
    if (!L.active) return false;
    // A whole hand card: to the part of it the engine shows.
    for (auto it = g_hand.rbegin(); it != g_hand.rend(); ++it) {
        const HandCard& c = *it;
        if (c.opponent || x < c.rect[0] || x >= c.rect[2] || y < c.rect[1] || y >= c.rect[3]) continue;
        g_onHand = true;
        g_cur[2] = x; g_cur[3] = y;
        g_curScale = (c.rect[2] - c.rect[0]) / 100;
        // To the bottom left of the card's visible strip: the engine's cursor
        // picture with its speech bubble (drawn whole at the mouse instead)
        // stays off the board there.
        x = c.clip[0] + std::min(8.0f, (c.clip[2] - c.clip[0]) / 2.0f);
        y = c.clip[3] - 4.0f;
        g_cur[0] = x; g_cur[1] = y;
        return true;
    }
    float px = (x - L.panel[0]) / L.scale, py = (y - L.panel[1]) / L.scale;
    if (px >= 0 && px < X0) { x = px; y = py; return true; }
    float u = x, v = y;
    Apply(L.toBoard, u, v);
    x = X0 + fminf(fmaxf(u, 0.0f), 1.0f) * (X1 - X0);
    y = L.y0 + fminf(fmaxf(v, 0.0f), 1.0f) * (L.y1 - L.y0);
    return true;
}

bool GameToClient(float& x, float& y)
{
    const Layout& L = g_layout;
    if (!L.active) return false;
    if (x < X0) { x = L.panel[0] + x * L.scale; y = L.panel[1] + y * L.scale; return true; }
    float u = (x - X0) / (X1 - X0), v = (y - L.y0) / (L.y1 - L.y0);
    Apply(L.toScreen, u, v);
    x = u; y = v;
    return true;
}

// The board's settings changed in the game are kept for the next start:
// pocrender_user.ini next to the game, taken over by the launcher.
static void SaveUserSettings()
{
    wchar_t path[MAX_PATH], v[16];
    swprintf_s(path, L"%spocrender_user.ini", g_gameDir);
    swprintf_s(v, L"%d", g_set.tableTilt);      WritePrivateProfileStringW(L"table", L"table_tilt", v, path);
    swprintf_s(v, L"%d", g_set.tableFov);       WritePrivateProfileStringW(L"table", L"table_fov", v, path);
    swprintf_s(v, L"%d", g_set.tableHandScale); WritePrivateProfileStringW(L"table", L"table_hand_scale", v, path);
    swprintf_s(v, L"%d", g_set.tableBoardScale); WritePrivateProfileStringW(L"table", L"table_board_scale", v, path);
}

// Alt + drag up/down tilts the board, Alt + wheel changes the field of view,
// Alt + Shift + wheel the size of the hand cards, Alt + Ctrl + wheel the board's.
bool OnMouse(UINT m, WPARAM w, LPARAM l)
{
    static bool drag;
    static int y0, tilt0;
    if (!g_duel || !g_set.table3d || !(GetKeyState(VK_MENU) & 0x8000)) {
        drag = false;
        return false;
    }
    int y = (short)HIWORD(l);
    switch (m) {
    case WM_LBUTTONDOWN: drag = true; y0 = y; tilt0 = g_set.tableTilt; return true;
    case WM_LBUTTONUP: if (drag) SaveUserSettings(); drag = false; return true;
    case WM_MOUSEMOVE:
        if (!drag) return false;
        g_set.tableTilt = std::clamp(tilt0 + (y0 - y) / 8, 0, 70);
        return true;
    case WM_MOUSEWHEEL: {
        int step = GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA * 5;
        if (GetKeyState(VK_SHIFT) & 0x8000) g_set.tableHandScale = std::clamp(g_set.tableHandScale + step, 50, 200);
        else if (GetKeyState(VK_CONTROL) & 0x8000) g_set.tableBoardScale = std::clamp(g_set.tableBoardScale + step, 50, 150);
        else g_set.tableFov = std::clamp(g_set.tableFov - step, 20, 120);
        SaveUserSettings();
        return true;
    }
    default:
        return drag;
    }
}

} // namespace table
