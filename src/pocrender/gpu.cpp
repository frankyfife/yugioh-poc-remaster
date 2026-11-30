// Direct3D 11 output: upscaled base frame + verified HD layers.
#include "pocrender.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <algorithm>
#include <math.h>
#include <unordered_map>

namespace gpu {

static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;
static IDXGISwapChain1* g_swap;
static ID3D11RenderTargetView* g_rtv;
static ID3D11Texture2D* g_screenTex;
static ID3D11ShaderResourceView* g_screenSrv;
static ID3D11VertexShader* g_vsFull;
static ID3D11VertexShader* g_vsQuad;
static ID3D11PixelShader* g_psBase;
static ID3D11PixelShader* g_psLayer;
static ID3D11PixelShader* g_psComposite;
static ID3D11VertexShader* g_vsHand;
static ID3D11PixelShader* g_psHand;
static ID3D11Buffer* g_cbHand;
static ID3D11PixelShader* g_psMask;
static ID3D11Texture2D* g_maskTex;
static ID3D11RenderTargetView* g_maskRtv;
static ID3D11ShaderResourceView* g_maskSrv;
// Glyph pixels of text and font pictures that are on screen (game
// resolution): the base filter leaves them out, so the new lettering is the
// only one there (no remains of the old pixel glyphs).
static ID3D11PixelShader* g_psGlyph;
static ID3D11Texture2D* g_glyphTex;
static ID3D11RenderTargetView* g_glyphRtv;
static ID3D11ShaderResourceView* g_glyphSrv;
// Where any known picture explains the frame (game resolution), read back to
// count the pixels nothing explains (table.cpp: overlays).
static ID3D11Texture2D* g_covTex;
static ID3D11RenderTargetView* g_covRtv;
static ID3D11Texture2D* g_covStage;
// The game's cursor picture over a whole hand card (the HD version, drawn
// at the mouse; with the Windows cursor without the hand).
static ID3D11PixelShader* g_psSprite;
static ID3D11ShaderResourceView* g_noMask;
static ID3D11Buffer* g_cbFrame;
static ID3D11Buffer* g_cbLayer;
static ID3D11Buffer* g_cbComp;
// The 4:3 picture is rendered into this texture (with mips for the blurred
// widescreen sides), then composited into the back buffer.
static ID3D11Texture2D* g_sceneTex;
static ID3D11RenderTargetView* g_sceneRtv;
static ID3D11ShaderResourceView* g_sceneSrv;
static int g_sceneW, g_sceneH;
static ID3D11SamplerState* g_linear;
static ID3D11BlendState* g_blend;
static ID3D11RasterizerState* g_raster;
static HWND g_hwnd;
static int g_rtW, g_rtH;
static bool g_failed;

struct FrameCB {
    float vp[4];        // x, y, w, h of the game's picture in render target pixels
    float rt[2];        // render target size
    float filter, debug;
    float gs[2];        // size of the game's picture (800x600 or widened)
    float pad0[2];
};
struct LayerCB {
    float clip[4];      // game pixels l, t, r, b (exact coverage)
    float quad[4];      // game pixels drawn (clip, grown by 1 for keyed fringes)
    float d[2], s[2];
    float sc[2], snap[2];
    float key[4];       // rgb, w = keyed
    float rot, text, fade, glyph;     // text: runtime HD text picture; fade: follow fades; glyph: text or font
};
struct HandCB {
    float rect[4];      // the card on the screen: l, t, r, b
    float rt[2];        // back buffer size
    float alpha, rot;   // fade with the split view; HD picture rotation
};
struct CompCB {
    float vp[4];        // where the scene goes in the back buffer
    float sides;        // 0 black, 1 extended (mirrored, blurred)
    float split;        // 1: duel split view (table.cpp)
    float time;         // seconds, for the background effect
    float fx;           // 1: mist and glints behind the frosted glass
    float panel[4];     // split view: panel top left and size, screen pixels
    float board[12];    // split view: screen pixel -> board unit square (3x3, rows padded)
    float field[4];     // the board's left edge, 0..1 of the scene width; far-side shade
    float bg[4];        // split view background: rgb, mode (0 board blurred, 1 colour, 2 frosted glass)
    float front[12];    // split view: screen pixel -> the glass board's front face (3x3, rows padded)
    float frontOn[4];
};

static const char* HLSL = R"(
cbuffer Frame : register(b0) { float4 vp; float2 rt; float filterMode; float debugTint; float2 gs; float2 pad0; };
cbuffer Layer : register(b1) { float4 clip; float4 quad; float2 d; float2 s; float2 sc; float2 snapSize; float4 key; float rot; float isText; float allowFade; float isGlyph; };
cbuffer Comp : register(b2) { float4 outVp; float sideMode; float split; float fxTime; float fxOn; float4 panel; float4 br0; float4 br1; float4 br2; float4 fieldX; float4 bgCol; float4 fr0; float4 fr1; float4 fr2; float4 frontOn; };
cbuffer Hand : register(b3) { float4 hRect; float2 hRt; float hAlpha; float hRot; };
Texture2D scr : register(t0);
Texture2D snap : register(t1);
Texture2D hd : register(t2);
Texture2D<float> coverMask : register(t3);   // 1 where a keyed picture is visible
Texture2D<float> glyphMask : register(t4);   // 1 on the glyph pixels of text and fonts
SamplerState lin : register(s0);

float4 VSFull(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 VSQuad(uint id : SV_VertexID) : SV_Position
{
    float2 c = float2(id & 1, id >> 1);
    float2 g = lerp(quad.xy, quad.zw, c);
    float2 px = vp.xy + g * vp.zw / gs;
    return float4(px / rt * float2(2, -2) + float2(-1, 1), 0, 1);
}

float2 GamePos(float4 pos) { return (pos.xy - vp.xy) * gs / vp.zw; }

float3 Px(int2 p) { return scr.Load(int3(clamp(p, int2(0, 0), int2(gs) - 1), 0)).rgb; }

// The frame's pixel for the base filter: glyph pixels of text and fonts
// are replaced by the average of the nearby other pixels.
float3 PxBase(int2 p)
{
    p = clamp(p, int2(0, 0), int2(gs) - 1);
    if (glyphMask.Load(int3(p, 0)) < 0.5) return Px(p);
    float3 acc = 0;
    float ws = 0;
    [loop] for (int y = -3; y <= 3; y++)
        [loop] for (int x = -3; x <= 3; x++) {
            int2 o = clamp(p + int2(x, y), int2(0, 0), int2(gs) - 1);
            if (glyphMask.Load(int3(o, 0)) > 0.5) continue;
            float w = 1.0 / (1 + x * x + y * y);
            acc += w * Px(o);
            ws += w;
        }
    return ws > 0 ? acc / ws : Px(p);
}

float3 CatRom(float2 q)
{
    float2 p = q - 0.5, i = floor(p), t = p - i;
    float2 w0 = t * (-0.5 + t * (1.0 - 0.5 * t));
    float2 w1 = 1.0 + t * t * (-2.5 + 1.5 * t);
    float2 w2 = t * (0.5 + t * (2.0 - 1.5 * t));
    float2 w3 = t * t * (-0.5 + 0.5 * t);
    float4 wx = float4(w0.x, w1.x, w2.x, w3.x), wy = float4(w0.y, w1.y, w2.y, w3.y);
    float3 c = 0;
    [unroll] for (int y = 0; y < 4; y++) {
        float3 r = 0;
        [unroll] for (int x = 0; x < 4; x++) r += wx[x] * PxBase(int2(i) + int2(x - 1, y - 1));
        c += wy[y] * r;
    }
    return saturate(c);
}

float4 PSBase(float4 pos : SV_Position) : SV_Target
{
    float2 q = GamePos(pos);
    if (any(q < 0) || any(q >= gs)) return float4(0, 0, 0, 1);
    float3 c;
    if (filterMode < 0.5) c = PxBase(int2(q));
    else if (filterMode < 1.5) {
        float2 p = q - 0.5, i = floor(p), t = p - i;
        c = lerp(lerp(PxBase(int2(i)), PxBase(int2(i) + int2(1, 0)), t.x), lerp(PxBase(int2(i) + int2(0, 1)), PxBase(int2(i) + int2(1, 1)), t.x), t.y);
    } else c = CatRom(q);
    return float4(c, 1);
}

float2 RotUV(float2 uv)
{
    if (rot < 0.5) return uv;
    if (rot < 1.5) return float2(1 - uv.y, uv.x);
    if (rot < 2.5) return 1 - uv;
    return float2(uv.y, 1 - uv.x);
}

// Picture pixel a game pixel samples. Stretched blits (sc != 1) may pick
// their source pixels from the pixel's corner instead of its centre.
int2 SrcPx(int2 p, float o) { return int2(floor((float2(p) + o - d) * sc + s)); }
bool Stretched() { return any(abs(sc - 1) > 1e-4); }

bool ShowsFrom(int2 p, int2 si)
{
    float3 sv = snap.Load(int3(si, 0)).rgb;
    if (key.w > 0.5 && all(abs(sv - key.rgb) < 0.5 / 255)) return false;
    return all(abs(sv - Px(p)) < 0.5 / 255);
}

// Is game pixel p showing this layer's picture (and not its colour key)?
bool Shows(int2 p)
{
    if (p.x < clip.x || p.y < clip.y || p.x >= clip.z || p.y >= clip.w) return false;
    return ShowsFrom(p, SrcPx(p, 0.5)) || (Stretched() && ShowsFrom(p, SrcPx(p, 0)));
}

// Does game pixel p show this layer's picture faded towards black or white
// (the factor k or amount a found from the pixel itself)? Returns the factor
// as rgb multiplier/offset in m (o = v * m.x + m.y).
bool FadeShows(int2 p, out float2 m)
{
    m = float2(1, 0);
    if (p.x < clip.x || p.y < clip.y || p.x >= clip.z || p.y >= clip.w) return false;
    float3 v = snap.Load(int3(SrcPx(p, 0.5), 0)).rgb, o = Px(p);
    if (key.w > 0.5 && all(abs(v - key.rgb) < 0.5 / 255)) return false;
    // The hand card under the cursor: every channel times 1.25 (kept <= 255).
    // Only that for hand cards (allowFade 2): the half transparent speech
    // bubble over them would pass for a fade towards white.
    if (all(abs(o - min(floor(v * 255 * 1.25) / 255, 1)) < 1.5 / 255)) { m = float2(1.25, 0); return true; }
    if (allowFade > 1.5) return false;
    float lv = dot(v, 1), lo = dot(o, 1);
    float k = (lo + 0.01) / (lv + 0.01);
    if (k <= 1.0 && all(abs(o - v * k) < 3.0 / 255)) { m = float2(k, 0); return true; }
    float a = (lo - lv) / max(3 - lv, 0.01);
    if (a >= 0 && a <= 1 && all(abs(o - lerp(v, 1, a)) < 3.0 / 255)) { m = float2(1 - a, a); return true; }
    return false;
}

// Text and fonts: their new lettering reaches up to 2 pixels around the old
// glyphs; the pictures below keep painting there.
bool NearGlyph(int2 p)
{
    [unroll] for (int y = -2; y <= 2; y++)
        [unroll] for (int x = -2; x <= 2; x++)
            if (Shows(p + int2(x, y))) return true;
    return false;
}

// Does a text or font layer draw its new lettering at game pixel qi? Near
// its glyphs (2 pixels), and only while every glyph pixel nearby is still on
// screen unchanged (else something was drawn over it).
bool GlyphDraws(int2 qi)
{
    if (qi.x < clip.x || qi.y < clip.y || qi.x >= clip.z || qi.y >= clip.w) return false;
    bool text = false, intact = true;
    [unroll] for (int y = -2; y <= 2; y++)
        [unroll] for (int x = -2; x <= 2; x++) {
            int2 p = qi + int2(x, y);
            if (p.x < clip.x || p.y < clip.y || p.x >= clip.z || p.y >= clip.w) continue;
            float3 sv = snap.Load(int3(SrcPx(p, 0.5), 0)).rgb;
            if (key.w > 0.5 && all(abs(sv - key.rgb) < 0.5 / 255)) continue;
            text = true;
            intact = intact && all(abs(sv - Px(p)) < 0.5 / 255);
        }
    return text && intact;
}

// Glyph pixels the base leaves out: exactly those the layer's new lettering
// replaces (where it would not draw, the old glyph stays).
float PSGlyph(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(floor(GamePos(pos)));
    if (!Shows(p) || !GlyphDraws(p)) discard;
    return 1;
}

float PSMask(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(floor(GamePos(pos)));
    if (isGlyph > 0.5) { if (!NearGlyph(p)) discard; return 1; }
    float2 m;
    if (!Shows(p) && !(allowFade > 0.5 && FadeShows(p, m))) discard;
    return 1;
}

// Part of this layer's picture (inside its rectangle, not its colour key)?
bool InPicture(int2 p)
{
    if (p.x < clip.x || p.y < clip.y || p.x >= clip.z || p.y >= clip.w) return false;
    if (key.w < 0.5) return true;
    bool c = any(abs(snap.Load(int3(SrcPx(p, 0.5), 0)).rgb - key.rgb) >= 0.5 / 255);
    return c || (Stretched() && any(abs(snap.Load(int3(SrcPx(p, 0), 0)).rgb - key.rgb) >= 0.5 / 255));
}


float4 PSLayer(float4 pos : SV_Position) : SV_Target
{
    float2 q = GamePos(pos);
    int2 qi = int2(floor(q));
    // Stay inside the part of the picture this blit uses: font strips and
    // sprite sheets would otherwise bleed the neighbouring glyph in.
    float2 sp = clamp((q - d) * sc + s, (clip.xy - d) * sc + s + 0.13, (clip.zw - d) * sc + s - 0.13);
    float4 c = hd.Sample(lin, RotUV(sp / snapSize));
    // Keyed pictures: the upscaler mixed the colour key into the soft edges
    // (alpha = edge coverage); take it out again.
    if (key.w > 0.5 && isText < 0.5 && c.a > 0.02 && c.a < 0.98)
        c.rgb = saturate((c.rgb - key.rgb * (1 - c.a)) / c.a);
    if (debugTint > 0.5) c.rgb = lerp(c.rgb, float3(0, 1, 0), 0.25);
    if (isGlyph > 0.5) {
        // Text and fonts: the old glyph pixels are gone from the base (PxBase),
        // so the new lettering goes on top with its own transparency.
        if (!GlyphDraws(qi)) discard;
        return float4(c.rgb, key.w > 0.5 ? c.a : 1);
    }
    float outA = key.w > 0.5 ? c.a : 1;
    if (Shows(qi)) return float4(c.rgb, outA);
    if (InPicture(qi)) {
        // An old glyph of text or a font over this picture: the base has
        // filled it from its surroundings (shadows included); a fade test
        // here would paint the old glyph's shape again (white or black).
        if (glyphMask.Load(int3(qi, 0)) > 0.5) discard;
        // Covered by a keyed picture drawn later: keep painting underneath,
        // so its soft HD edges blend over HD instead of the old pixel edge.
        if (coverMask.Load(int3(qi, 0)) > 0.5) return float4(c.rgb, outA);
        // Fading towards black or white: follow the fade with the HD picture.
        float2 m;
        if (allowFade > 0.5 && FadeShows(qi, m)) return float4(c.rgb * m.x + m.y, outA);
    }
    // Keyed pictures: let the HD edge fade out over the neighbouring pixels
    // (diagonals too, else the coarse original outline shows as steps). Where
    // the upscaled picture is close to the key colour it is background, e.g.
    // around the glyphs of a number font, which has no alpha of its own.
    // Only inside the blit's rectangle: beyond it lies the next glyph.
    bool inClip = qi.x >= clip.x && qi.y >= clip.y && qi.x < clip.z && qi.y < clip.w;
    if (key.w > 0.5 && inClip && (Shows(qi + int2(1, 0)) || Shows(qi - int2(1, 0)) || Shows(qi + int2(0, 1)) || Shows(qi - int2(0, 1)) ||
                        Shows(qi + int2(1, 1)) || Shows(qi - int2(1, 1)) || Shows(qi + int2(1, -1)) || Shows(qi - int2(1, -1))))
        return float4(c.rgb, c.a * smoothstep(0.04, 0.3, length(c.rgb - key.rgb)));
    discard;
    return 0;
}
)" R"(
// Back buffer: the scene 1:1 in the middle; the widescreen sides continue it
// as a mirror image that gets blurrier, darker and less saturated outwards,
// with a soft shadow along the edge of the picture. t0 is the scene here.
float Hash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
float Noise(float2 p)
{
    float2 i = floor(p), f = frac(p), u = f * f * (3 - 2 * f);
    return lerp(lerp(Hash(i), Hash(i + float2(1, 0)), u.x), lerp(Hash(i + float2(0, 1)), Hash(i + 1), u.x), u.y);
}

// Behind the frosted glass, very faint: slowly drifting mist and many tiny
// golden glints that swell and fade gently (q: screen position in picture
// heights). Two layers of glints at different sizes for a little depth.
float Glints(float2 q, float density, float size, float t)
{
    float2 g = q * density, cell = floor(g);
    float h = Hash(cell);
    float2 at = float2(Hash(cell + 1.7), Hash(cell + 3.1)) * 0.7 + 0.15;
    float pulse = 0.5 + 0.5 * sin(t * (0.25 + 0.35 * Hash(cell + 7.7)) + h * 6.283);
    pulse = pulse * pulse * pulse * pulse;                          // mostly dim, soft peaks
    return (h > 0.45) * pulse * smoothstep(size, 0.0, length(frac(g) - at));
}

float3 GlassFx(float2 q, float3 col)
{
    float t = fxTime;
    float2 w = q * 1.6 + float2(t * 0.015, t * 0.006);
    float mist = Noise(w) * 0.6 + Noise(w * 2.1 + 5.3) * 0.3 + Noise(w * 4.3 - t * 0.01) * 0.1;
    float3 c = col * (mist - 0.5) * 0.5;
    float glow = Glints(q + float2(t * 0.002, 0), 38, 0.07, t) * 0.12 + Glints(q * 0.9 + 3.3, 22, 0.09, t * 0.8) * 0.08;
    return c + float3(1.0, 0.84, 0.5) * glow;
}

// A whole hand card (table.cpp, HandCard) with rounded corners and a soft
// shadow below it; the quad has room around the card for the shadow.
float4 VSHand(uint id : SV_VertexID) : SV_Position
{
    float m = hAlpha < 0 ? 0 : (hRect.w - hRect.y) * 0.1;
    float2 c = float2(id & 1, id >> 1);
    float2 px = lerp(hRect.xy - m, hRect.zw + m, c);
    return float4(px / hRt * float2(2, -2) + float2(-1, 1), 0, 1);
}

float RoundRect(float2 p, float2 ctr, float2 half, float r)
{
    float2 q = abs(p - ctr) - (half - r);
    return length(max(q, 0)) + min(max(q.x, q.y), 0) - r;
}

float4 PSHand(float4 pos : SV_Position) : SV_Target
{
    float2 size = hRect.zw - hRect.xy, half = size / 2, ctr = hRect.xy + half;
    float r = size.x * 0.035;
    float d = RoundRect(pos.xy, ctr, half, r);
    float ds = RoundRect(pos.xy, ctr + float2(size.x * 0.02, size.y * 0.03), half, r);
    float shadow = 0.55 * saturate(1 - ds / (size.y * 0.07));
    float2 uv = saturate((pos.xy - hRect.xy) / size);
    float2 ruv = hRot < 0.5 ? uv : hRot < 1.5 ? float2(1 - uv.y, uv.x) : hRot < 2.5 ? 1 - uv : float2(uv.y, 1 - uv.x);
    float3 card = hd.Sample(lin, ruv).rgb;
    float a = saturate(0.5 - d);
    float alpha = a + shadow * (1 - a);
    return float4(card * a / max(alpha, 1e-4), alpha * hAlpha);
}

// Duel split view (table.cpp): the panel flat at its place, the board through
// the homography of its quadrilateral, around it the board blurred and dark.
float4 PSComposite(float4 pos : SV_Position) : SV_Target
{
    float2 p = pos.xy - outVp.xy;
    // Board unit square of this pixel; derivatives outside the branch.
    float3 hb = float3(dot(br0.xyz, float3(pos.xy, 1)), dot(br1.xyz, float3(pos.xy, 1)), dot(br2.xyz, float3(pos.xy, 1)));
    float2 b = hb.xy / hb.z;
    float2 suv = float2(fieldX.x + b.x * (1 - fieldX.x), fieldX.z + b.y * (fieldX.w - fieldX.z));
    float2 gx = ddx(suv), gy = ddy(suv), fw = max(fwidth(b), 1e-6);
    if (split > 0.5) {
        int2 pp = int2(pos.xy - panel.xy);
        if (all(pp >= 0) && pp.x < panel.z && pp.y < panel.w) return scr.Load(int3(pp, 0));
        float3 c = scr.SampleGrad(lin, saturate(suv), gx, gy).rgb;
        c *= lerp(1 - fieldX.y, 1, saturate(b.y));   // the far side a little darker
        // Signed distance to the board's edge in screen pixels (> 0 outside).
        float2 outside = max(max(-b, b - 1), 0) / fw, inside = min(b, 1 - b) / fw;
        float d = any(outside > 0) ? max(outside.x, outside.y) : -min(inside.x, inside.y);
        if (hb.z <= 0) d = 1e6;                        // beyond the horizon
        c += 0.12 * saturate(1 + d / 2.5);             // the glass plate's lit rim
        float3 back;
        if (bgCol.w < 0.5) back = scr.SampleLevel(lin, saturate(suv), 6).rgb * 0.28;
        else if (bgCol.w < 1.5) back = bgCol.rgb;
        else {
            // Frosted glass over the whole picture, in one colour: only the
            // brightness of what lies behind it shows, very blurred.
            float2 g = saturate(p / outVp.zw);
            float lum = 0;
            [unroll] for (int j = -1; j <= 1; j++)
                [unroll] for (int i = -1; i <= 1; i++)
                    lum += dot(scr.SampleLevel(lin, g + float2(i, j) * 0.06, 7).rgb, float3(0.299, 0.587, 0.114));
            back = bgCol.rgb * (0.55 + 0.9 * lum / 9) + 0.04;
            if (fxOn > 0.5) back += GlassFx(pos.xy / outVp.w, bgCol.rgb + 0.1);
            back = saturate(back);
        }
        // The glass plate's front face below the near edge: the background
        // through tinted glass, the board's near edge glowing in it, light on
        // its upper rim and a thin lit lower edge.
        if (frontOn.x > 0.5) {
            float3 hf = float3(dot(fr0.xyz, float3(pos.xy, 1)), dot(fr1.xyz, float3(pos.xy, 1)), dot(fr2.xyz, float3(pos.xy, 1)));
            float2 f = hf.xy / hf.z, ffw = max(fwidth(f), 1e-6);
            float2 fo = max(max(-f, f - 1), 0) / ffw, fi = min(f, 1 - f) / ffw;
            float df = any(fo > 0) ? max(fo.x, fo.y) : -min(fi.x, fi.y);
            if (hf.z > 0 && df < 1) {
                float3 edge = scr.SampleLevel(lin, float2(fieldX.x + saturate(f.x) * (1 - fieldX.x), fieldX.w - 0.004), 4).rgb;
                float3 g = lerp(back, edge, 0.45) * lerp(1.05, 0.7, saturate(f.y));
                g += 0.22 * smoothstep(0.25, 0.0, f.y) + 0.10 * smoothstep(0.8, 1.0, f.y);
                back = lerp(saturate(g), back, saturate(df + 0.5));
            }
        }
        return float4(lerp(c, back, saturate(d + 0.5)), 1);
    }
    if (all(p >= 0) && all(p < outVp.zw)) return scr.Load(int3(p, 0));
    if (sideMode < 0.5) return float4(0, 0, 0, 1);
    float2 m = p, dist = 0;
    if (p.x < 0) { dist.x = -p.x; m.x = dist.x; }
    else if (p.x >= outVp.z) { dist.x = p.x - outVp.z; m.x = outVp.z - 1 - dist.x; }
    if (p.y < 0) { dist.y = -p.y; m.y = dist.y; }
    else if (p.y >= outVp.w) { dist.y = p.y - outVp.w; m.y = outVp.w - 1 - dist.y; }
    m = clamp(m, 0, outVp.zw - 1);
    float d = max(dist.x, dist.y);
    float side = max(max(outVp.x, outVp.y), 1);
    float t = saturate(d / side);
    float lod = 5.5 + 2.0 * t;
    float2 uv = (m + 0.5) / outVp.zw, step = exp2(lod) / outVp.zw;
    float3 c = 0;
    [unroll] for (int j = -1; j <= 1; j++)
        [unroll] for (int i = -1; i <= 1; i++)
            c += (i == 0 ? 2 : 1) * (j == 0 ? 2 : 1) * scr.SampleLevel(lin, uv + float2(i, j) * step, lod).rgb;
    c /= 16;
    float lum = dot(c, float3(0.299, 0.587, 0.114));
    c = lerp(c, lum.xxx, 0.2 + 0.3 * t);
    c *= lerp(0.6, 0.3, t);
    c *= lerp(0.45, 1.0, saturate(d / (side * 0.06)));
    return float4(c, 1);
}

// The game's cursor picture (hand, speech bubble "Aktivieren!" / "Setze!!")
// over a whole hand card (table.cpp): its HD picture in the quad hRect (VSHand
// without margin: hAlpha < 0), the hand left out where t7 says so.
Texture2D handMask : register(t7);
float4 PSSprite(float4 pos : SV_Position) : SV_Target
{
    float2 uv = (pos.xy - hRect.xy) / (hRect.zw - hRect.xy);
    if (any(uv < 0) || any(uv > 1)) discard;
    float4 c = hd.Sample(lin, uv);
    c.a *= 1 - smoothstep(0.2, 0.6, handMask.Sample(lin, uv).a);
    return c;
}
)";

static ID3DBlob* Compile(const char* entry, const char* target)
{
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(HLSL, strlen(HLSL), "pocrender.hlsl", nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) logf("shader %s: %s", entry, err ? (const char*)err->GetBufferPointer() : "failed");
    if (err) err->Release();
    return code;
}

bool Init()
{
    if (g_dev) return true;
    if (g_failed) return false;
    g_failed = true;
    D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 2,
                                   D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx);
    if (FAILED(hr)) { logf("D3D11CreateDevice failed %08lx", hr); return false; }

    ID3DBlob* b;
    if (!(b = Compile("VSFull", "vs_5_0"))) return false;
    g_dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vsFull); b->Release();
    if (!(b = Compile("VSQuad", "vs_5_0"))) return false;
    g_dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vsQuad); b->Release();
    if (!(b = Compile("PSBase", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psBase); b->Release();
    if (!(b = Compile("PSLayer", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psLayer); b->Release();
    if (!(b = Compile("PSMask", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psMask); b->Release();
    if (!(b = Compile("PSGlyph", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psGlyph); b->Release();
    if (!(b = Compile("PSComposite", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psComposite); b->Release();
    if (!(b = Compile("VSHand", "vs_5_0"))) return false;
    g_dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vsHand); b->Release();
    if (!(b = Compile("PSHand", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psHand); b->Release();
    if (!(b = Compile("PSSprite", "ps_5_0"))) return false;
    g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psSprite); b->Release();

    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = sizeof(FrameCB);
    g_dev->CreateBuffer(&bd, nullptr, &g_cbFrame);
    bd.ByteWidth = sizeof(CompCB);
    g_dev->CreateBuffer(&bd, nullptr, &g_cbComp);
    bd.ByteWidth = sizeof(HandCB);
    g_dev->CreateBuffer(&bd, nullptr, &g_cbHand);
    bd.ByteWidth = sizeof(LayerCB);
    g_dev->CreateBuffer(&bd, nullptr, &g_cbLayer);

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = g_gameW; td.Height = g_gameH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_dev->CreateTexture2D(&td, nullptr, &g_screenTex);
    g_dev->CreateShaderResourceView(g_screenTex, nullptr, &g_screenSrv);

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&sd, &g_linear);

    D3D11_BLEND_DESC bl = {};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dev->CreateBlendState(&bl, &g_blend);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    g_dev->CreateRasterizerState(&rd, &g_raster);
    g_failed = false;
    logf("d3d11 ready");
    return true;
}

ID3D11ShaderResourceView* CreateSnapshot(const uint8_t* bits, int stride, int w, int h)
{
    if (!Init()) return nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { bits, (UINT)stride, 0 };
    ID3D11Texture2D* t = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, &init, &t))) {
        g_dev->CreateShaderResourceView(t, nullptr, &srv);
        t->Release();
    }
    return srv;
}

// RGBA8 texture with a full mip chain built on the CPU (2x2 box filter), so
// it can be created from the loader thread.
ID3D11ShaderResourceView* CreateTexture(const uint8_t* rgba, int w, int h)
{
    if (!Init()) return nullptr;
    std::vector<std::vector<uint8_t>> levels;
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    std::vector<int> lw = { w }, lh = { h };
    while (lw.back() > 1 || lh.back() > 1) {
        int pw = lw.back(), ph = lh.back(), nw = std::max(1, pw / 2), nh = std::max(1, ph / 2);
        const uint8_t* src = levels.empty() ? rgba : levels.back().data();
        std::vector<uint8_t> dst((size_t)nw * nh * 4);
        for (int y = 0; y < nh; y++) {
            int y0 = std::min(2 * y, ph - 1), y1 = std::min(2 * y + 1, ph - 1);
            for (int x = 0; x < nw; x++) {
                int x0 = std::min(2 * x, pw - 1), x1 = std::min(2 * x + 1, pw - 1);
                for (int c = 0; c < 4; c++) {
                    int v = src[((size_t)y0 * pw + x0) * 4 + c] + src[((size_t)y0 * pw + x1) * 4 + c] +
                            src[((size_t)y1 * pw + x0) * 4 + c] + src[((size_t)y1 * pw + x1) * 4 + c];
                    dst[((size_t)y * nw + x) * 4 + c] = (uint8_t)((v + 2) >> 2);
                }
            }
        }
        levels.push_back(std::move(dst));
        lw.push_back(nw); lh.push_back(nh);
    }
    init.push_back({ rgba, (UINT)w * 4, 0 });
    for (size_t i = 0; i < levels.size(); i++) init.push_back({ levels[i].data(), (UINT)lw[i + 1] * 4, 0 });

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = (UINT)init.size(); td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* t = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, init.data(), &t))) {
        g_dev->CreateShaderResourceView(t, nullptr, &srv);
        t->Release();
    }
    return srv;
}

static void CreateTargets()
{
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
        g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv);
        bb->Release();
    }
}

bool AttachWindow(HWND hwnd)
{
    if (!Init()) return false;
    g_hwnd = hwnd;
    RECT rc;
    GetClientRect(hwnd, &rc);
    g_rtW = std::max(1L, rc.right); g_rtH = std::max(1L, rc.bottom);
    IDXGIDevice* dxdev = nullptr;
    IDXGIAdapter* ad = nullptr;
    IDXGIFactory2* fac = nullptr;
    g_dev->QueryInterface(IID_PPV_ARGS(&dxdev));
    dxdev->GetAdapter(&ad);
    ad->GetParent(IID_PPV_ARGS(&fac));
    DXGI_ADAPTER_DESC adesc;
    ad->GetDesc(&adesc);
    logf("adapter: %ls", adesc.Description);
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = g_rtW; sd.Height = g_rtH;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = fac->CreateSwapChainForHwnd(g_dev, hwnd, &sd, nullptr, nullptr, &g_swap);
    if (SUCCEEDED(hr)) fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    fac->Release(); ad->Release(); dxdev->Release();
    if (FAILED(hr)) { logf("CreateSwapChainForHwnd failed %08lx", hr); return false; }
    CreateTargets();
    logf("swap chain %dx%d", g_rtW, g_rtH);
    return true;
}

// Whole pixels, so the scene texture maps 1:1 onto the back buffer.
void ClientSize(float& w, float& h)
{
    w = (float)(g_rtW ? g_rtW : g_gameW); h = (float)(g_rtH ? g_rtH : g_gameH);
}

void Viewport(float& x, float& y, float& w, float& h)
{
    if (g_set.stretch || !g_rtW) { x = 0; y = 0; w = (float)(g_rtW ? g_rtW : g_gameW); h = (float)(g_rtH ? g_rtH : g_gameH); return; }
    float s = std::min((float)g_rtW / g_gameW, (float)g_rtH / g_gameH);
    w = floorf(g_gameW * s + 0.5f); h = floorf(g_gameH * s + 0.5f);
    x = floorf((g_rtW - w) * 0.5f); y = floorf((g_rtH - h) * 0.5f);
}

static void EnsureMask()
{
    if (g_maskTex) return;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = g_gameW; td.Height = g_gameH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_maskTex))) return;
    g_dev->CreateRenderTargetView(g_maskTex, nullptr, &g_maskRtv);
    g_dev->CreateShaderResourceView(g_maskTex, nullptr, &g_maskSrv);
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &g_glyphTex))) {
        g_dev->CreateRenderTargetView(g_glyphTex, nullptr, &g_glyphRtv);
        g_dev->CreateShaderResourceView(g_glyphTex, nullptr, &g_glyphSrv);
    }
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &g_covTex))) g_dev->CreateRenderTargetView(g_covTex, nullptr, &g_covRtv);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_dev->CreateTexture2D(&td, nullptr, &g_covStage);
}

static void EnsureScene(int w, int h)
{
    if (g_sceneTex && g_sceneW == w && g_sceneH == h) return;
    if (g_sceneSrv) g_sceneSrv->Release();
    if (g_sceneRtv) g_sceneRtv->Release();
    if (g_sceneTex) g_sceneTex->Release();
    g_sceneSrv = nullptr; g_sceneRtv = nullptr; g_sceneTex = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 0; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_sceneTex))) { logf("scene texture %dx%d FAILED", w, h); return; }
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = td.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dev->CreateRenderTargetView(g_sceneTex, &rd, &g_sceneRtv);
    g_dev->CreateShaderResourceView(g_sceneTex, nullptr, &g_sceneSrv);
    g_sceneW = w; g_sceneH = h;
    logf("scene %dx%d", w, h);
}

static void SaveShot(long frameNo)
{
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_swap->GetBuffer(0, IID_PPV_ARGS(&bb)))) return;
    D3D11_TEXTURE2D_DESC td;
    bb->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &st))) {
        g_ctx->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            wchar_t path[MAX_PATH];
            swprintf_s(path, L"%spocrender_shot_%ld.bmp", g_gameDir, frameNo);
            FILE* f = nullptr;
            if (!_wfopen_s(&f, path, L"wb") && f) {
                BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(54 + td.Width * td.Height * 4), 0, 0, 54 };
                BITMAPINFOHEADER ih = { sizeof(ih), (LONG)td.Width, -(LONG)td.Height, 1, 32, BI_RGB };
                fwrite(&fh, sizeof(fh), 1, f);
                fwrite(&ih, sizeof(ih), 1, f);
                for (UINT y = 0; y < td.Height; y++) fwrite((uint8_t*)m.pData + (size_t)y * m.RowPitch, 4, td.Width, f);
                fclose(f);
                logf("shot %ls", path);
            }
            g_ctx->Unmap(st, 0);
        }
        st->Release();
    }
    bb->Release();
}

static void Upload(ID3D11Buffer* b, const void* data, size_t size)
{
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, data, size); g_ctx->Unmap(b, 0); }
}

static void SetLayer(const Layer& l)
{
    LayerCB lc = {};
    for (int k = 0; k < 4; k++) lc.clip[k] = (float)l.clip[k];
    bool glyph = l.keyed && (!l.atom->hd || l.atom->hd->font) && (l.atom->hd || l.atom->hdTex);
    float grow = glyph ? 2.0f : l.keyed ? 1.0f : 0.0f;
    lc.quad[0] = std::max(0.0f, lc.clip[0] - grow); lc.quad[1] = std::max(0.0f, lc.clip[1] - grow);
    lc.quad[2] = std::min((float)g_gameW, lc.clip[2] + grow); lc.quad[3] = std::min((float)g_gameH, lc.clip[3] + grow);
    lc.d[0] = l.dx; lc.d[1] = l.dy; lc.s[0] = l.sx; lc.s[1] = l.sy;
    lc.sc[0] = l.scx; lc.sc[1] = l.scy;
    lc.snap[0] = (float)l.atom->w; lc.snap[1] = (float)l.atom->h;
    lc.key[0] = ((l.keyColor >> 16) & 255) / 255.0f;
    lc.key[1] = ((l.keyColor >> 8) & 255) / 255.0f;
    lc.key[2] = (l.keyColor & 255) / 255.0f;
    lc.key[3] = l.keyed ? 1.0f : 0.0f;
    lc.rot = l.atom->hd ? (float)l.atom->hd->rot : 0.0f;
    lc.text = (!l.atom->hd && l.keyed) ? 1.0f : 0.0f;
    lc.glyph = glyph ? 1.0f : 0.0f;
    // Fades (towards black or white) are followed only for big pictures; hand
    // cards only get the lighter look of the one under the cursor (2).
    bool big = (l.clip[2] - l.clip[0]) * (l.clip[3] - l.clip[1]) >= g_gameW * g_gameH / 4;
    lc.fade = big ? 1.0f : table::IsHandLayer(l) ? 2.0f : 0.0f;
    Upload(g_cbLayer, &lc, sizeof(lc));
}

// Pixels of the board (and of a strip across its left edge) that no layer
// shows: effects, cut-ins and banners drawn by other means than the blits
// we know. Rendered at game resolution and read back right away.
static void Coverage(const std::vector<Layer>& layers, int& board, int& seam, long frameNo)
{
    EnsureMask();
    if (!g_covRtv || !g_covStage) return;
    FrameCB mc = {};
    mc.vp[2] = mc.rt[0] = mc.gs[0] = (float)g_gameW;
    mc.vp[3] = mc.rt[1] = mc.gs[1] = (float)g_gameH;
    Upload(g_cbFrame, &mc, sizeof(mc));
    float zero[4] = {};
    if (!g_covRtv) return;
    g_ctx->ClearRenderTargetView(g_covRtv, zero);
    D3D11_VIEWPORT vp = { 0, 0, (float)g_gameW, (float)g_gameH, 0, 1 };
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(g_raster);
    g_ctx->OMSetRenderTargets(1, &g_covRtv, nullptr);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_ctx->VSSetShader(g_vsQuad, nullptr, 0);
    g_ctx->PSSetShader(g_psMask, nullptr, 0);
    g_ctx->VSSetConstantBuffers(0, 1, &g_cbFrame);
    g_ctx->PSSetConstantBuffers(0, 1, &g_cbFrame);
    g_ctx->VSSetConstantBuffers(1, 1, &g_cbLayer);
    g_ctx->PSSetConstantBuffers(1, 1, &g_cbLayer);
    g_ctx->PSSetShaderResources(0, 1, &g_screenSrv);
    for (const Layer& l : layers) {
        if (!l.atom->snap) continue;
        SetLayer(l);
        g_ctx->PSSetShaderResources(1, 1, &l.atom->snap);
        g_ctx->Draw(4, 0);
    }
    g_ctx->CopyResource(g_covStage, g_covTex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(g_covStage, 0, D3D11_MAP_READ, 0, &m))) return;
    int x0 = (int)table::X0;
    for (int y = (int)table::HAND_OPP_END; y < (int)table::HAND_OWN_START; y++) {
        const uint8_t* r = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
        for (int x = x0 - 24; x < x0 + 24; x++) seam += !r[x];
        for (int x = x0 + 24; x < g_gameW; x++) board += !r[x];
    }
    if (g_set.debug && std::find(g_set.shots.begin(), g_set.shots.end(), frameNo) != g_set.shots.end()) {
        wchar_t path[MAX_PATH];
        swprintf_s(path, L"%spocrender_shot_%ld_cover.pgm", g_gameDir, frameNo);
        FILE* f = nullptr;
        if (!_wfopen_s(&f, path, L"wb") && f) {
            fprintf(f, "P5 %d %d 255\n", g_gameW, g_gameH);
            for (int y = 0; y < g_gameH; y++) fwrite((const uint8_t*)m.pData + (size_t)y * m.RowPitch, 1, g_gameW, f);
            fclose(f);
        }
    }
    g_ctx->Unmap(g_covStage, 0);
}

void Present(const uint8_t* frame, int stride, const std::vector<Layer>& layers, long frameNo)
{
    if (!g_swap) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    if (rc.right > 0 && rc.bottom > 0 && (rc.right != g_rtW || rc.bottom != g_rtH)) {
        // the back buffer must not be bound while the swap chain resizes
        g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
        if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
        g_ctx->Flush();
        HRESULT hr = g_swap->ResizeBuffers(0, rc.right, rc.bottom, DXGI_FORMAT_UNKNOWN, 0);
        if (SUCCEEDED(hr)) { g_rtW = rc.right; g_rtH = rc.bottom; }
        CreateTargets();
        logf("resized to %dx%d%s (0x%08lx)", (int)rc.right, (int)rc.bottom, SUCCEEDED(hr) ? "" : " FAILED", (unsigned long)hr);
    }
    if (!g_rtv) return;

    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(g_screenTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (int y = 0; y < g_gameH; y++) memcpy((uint8_t*)m.pData + (size_t)y * m.RowPitch, frame + (ptrdiff_t)y * stride, (size_t)g_gameW * 4);
        g_ctx->Unmap(g_screenTex, 0);
    }

    // The 3D duel board decides on its view for this frame (overlays: 4:3).
    int uncBoard = 0, uncSeam = 0;
    if (g_set.table3d) Coverage(layers, uncBoard, uncSeam, frameNo);
    table::Update(layers, uncBoard, uncSeam);
    const table::Layout& tl = table::Current();

    float ox, oy, ow, oh;
    Viewport(ox, oy, ow, oh);
    EnsureScene((int)ow, (int)oh);
    if (!g_sceneRtv) return;

    // 1) The 4:3 picture into the scene texture.
    FrameCB fc = {};
    fc.vp[2] = ow; fc.vp[3] = oh;
    fc.rt[0] = ow; fc.rt[1] = oh;
    fc.filter = (float)g_set.filter;
    fc.gs[0] = (float)g_gameW; fc.gs[1] = (float)g_gameH;
    fc.debug = g_set.debug ? 1.0f : 0.0f;
    if (SUCCEEDED(g_ctx->Map(g_cbFrame, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &fc, sizeof(fc)); g_ctx->Unmap(g_cbFrame, 0); }

    D3D11_VIEWPORT vp = { 0, 0, ow, oh, 0, 1 };
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(g_raster);
    g_ctx->OMSetRenderTargets(1, &g_sceneRtv, nullptr);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->VSSetConstantBuffers(0, 1, &g_cbFrame);
    g_ctx->PSSetConstantBuffers(0, 1, &g_cbFrame);
    g_ctx->VSSetConstantBuffers(1, 1, &g_cbLayer);
    g_ctx->PSSetConstantBuffers(1, 1, &g_cbLayer);
    g_ctx->PSSetSamplers(0, 1, &g_linear);
    g_ctx->PSSetShaderResources(0, 1, &g_screenSrv);

    // Textures of the layers; a picture filling much of the screen that is
    // still loading is waited for briefly (once), instead of showing the soft
    // original first.
    std::vector<ID3D11ShaderResourceView*> tex(layers.size());
    if (g_set.hd)
        for (size_t i = 0; i < layers.size(); i++) {
            const Layer& l = layers[i];
            tex[i] = l.atom->hdTex ? l.atom->hdTex : l.atom->hd ? pack::Get(l.atom->hd) : nullptr;
            int area = (l.clip[2] - l.clip[0]) * (l.clip[3] - l.clip[1]);
            if (!tex[i] && l.atom->hd && area >= g_gameW * g_gameH / 4) tex[i] = pack::WaitFor(l.atom->hd, 400);
        }
    auto isGlyph = [&](const Layer& l) { return l.keyed && (!l.atom->hd || l.atom->hd->font) && (l.atom->hd || l.atom->hdTex); };

    // Glyph pixels of the text and font pictures that have their new
    // lettering ready: left out of the base below.
    EnsureMask();
    if (g_glyphRtv) {
        float zero[4] = {};
        g_ctx->ClearRenderTargetView(g_glyphRtv, zero);
        FrameCB gc = fc;
        gc.vp[0] = gc.vp[1] = 0;
        gc.vp[2] = gc.rt[0] = (float)g_gameW; gc.vp[3] = gc.rt[1] = (float)g_gameH;
        Upload(g_cbFrame, &gc, sizeof(gc));
        D3D11_VIEWPORT gvp = { 0, 0, (float)g_gameW, (float)g_gameH, 0, 1 };
        g_ctx->RSSetViewports(1, &gvp);
        g_ctx->OMSetRenderTargets(1, &g_glyphRtv, nullptr);
        g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_ctx->VSSetShader(g_vsQuad, nullptr, 0);
        g_ctx->PSSetShader(g_psGlyph, nullptr, 0);
        for (size_t i = 0; i < layers.size(); i++) {
            const Layer& l = layers[i];
            if (!tex[i] || !l.atom->snap || !isGlyph(l)) continue;
            SetLayer(l);
            g_ctx->PSSetShaderResources(1, 1, &l.atom->snap);
            g_ctx->Draw(4, 0);
        }
        Upload(g_cbFrame, &fc, sizeof(fc));
        g_ctx->RSSetViewports(1, &vp);
        g_ctx->OMSetRenderTargets(1, &g_sceneRtv, nullptr);
    }

    // Base: the original frame, upscaled.
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_vsFull, nullptr, 0);
    g_ctx->PSSetShader(g_psBase, nullptr, 0);
    g_ctx->PSSetShaderResources(4, 1, &g_glyphSrv);
    g_ctx->Draw(3, 0);
    ID3D11ShaderResourceView* noGlyph[1] = {};
    g_ctx->PSSetShaderResources(4, 1, noGlyph);   // a render target again next frame

    // HD layers in blit order.
    int drawn = 0, waiting = 0;
    if (g_set.hd) {
        // In the 3D view the engine's hand strips are left off the board (the
        // cards are drawn whole elsewhere): like a keyed picture on top, they
        // let the pictures below them paint their HD pixels there.
        auto strip = [&](const Layer& l) { return tl.strip && table::IsHandLayer(l); };
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_ctx->VSSetShader(g_vsQuad, nullptr, 0);

        // a) Mask of where keyed pictures (sprites with transparent parts)
        //    are visible, at game resolution: layers below them keep drawing there.
        EnsureMask();
        float zero[4] = {};
        if (g_maskRtv) g_ctx->ClearRenderTargetView(g_maskRtv, zero);
        FrameCB mc = fc;
        mc.vp[2] = mc.rt[0] = (float)g_gameW; mc.vp[3] = mc.rt[1] = (float)g_gameH;
        if (SUCCEEDED(g_ctx->Map(g_cbFrame, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &mc, sizeof(mc)); g_ctx->Unmap(g_cbFrame, 0); }
        D3D11_VIEWPORT mvp = { 0, 0, (float)g_gameW, (float)g_gameH, 0, 1 };
        g_ctx->RSSetViewports(1, &mvp);
        g_ctx->OMSetRenderTargets(1, &g_maskRtv, nullptr);
        g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        g_ctx->PSSetShader(g_psMask, nullptr, 0);
        for (size_t i = 0; i < layers.size(); i++) {
            const Layer& l = layers[i];
            // (not text and fonts: below them the base keeps what the frame
            // had around the glyphs, e.g. a shadow, see PxBase)
            if (!l.atom->snap || (!strip(l) && (!tex[i] || !l.keyed || !l.atom->hd || l.atom->hd->font))) continue;
            SetLayer(l);
            g_ctx->PSSetShaderResources(1, 1, &l.atom->snap);
            g_ctx->Draw(4, 0);
        }

        // b) The layers into the scene.
        if (SUCCEEDED(g_ctx->Map(g_cbFrame, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &fc, sizeof(fc)); g_ctx->Unmap(g_cbFrame, 0); }
        g_ctx->RSSetViewports(1, &vp);
        g_ctx->OMSetRenderTargets(1, &g_sceneRtv, nullptr);
        g_ctx->OMSetBlendState(g_blend, nullptr, 0xFFFFFFFF);
        g_ctx->PSSetShader(g_psLayer, nullptr, 0);
        g_ctx->PSSetShaderResources(3, 1, &g_maskSrv);
        g_ctx->PSSetShaderResources(4, 1, &g_glyphSrv);
        for (size_t i = 0; i < layers.size(); i++) {
            const Layer& l = layers[i];
            if (strip(l)) continue;
            if (!tex[i] || !l.atom->snap) { waiting++; continue; }
            SetLayer(l);
            ID3D11ShaderResourceView* srv[2] = { l.atom->snap, tex[i] };
            g_ctx->PSSetShaderResources(1, 2, srv);
            g_ctx->Draw(4, 0);
            drawn++;
        }
        ID3D11ShaderResourceView* none4[1] = {};
        g_ctx->PSSetShaderResources(3, 1, none4);   // the mask is a render target again next frame
        g_ctx->PSSetShaderResources(4, 1, none4);   // so is the glyph mask
    }

    // 2) Scene into the back buffer, widescreen sides around it.
    g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_ctx->GenerateMips(g_sceneSrv);
    CompCB cc = {};
    cc.vp[0] = ox; cc.vp[1] = oy; cc.vp[2] = ow; cc.vp[3] = oh;
    cc.sides = (float)g_set.sides;
    if (tl.active) {
        cc.split = 1;
        cc.panel[0] = tl.panel[0]; cc.panel[1] = tl.panel[1];
        cc.panel[2] = floorf(table::X0 * tl.scale); cc.panel[3] = oh;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) cc.board[r * 4 + c] = tl.toBoard[r * 3 + c];
        cc.field[0] = table::X0 / g_gameW;
        cc.field[1] = 0.25f * tl.amount;
        cc.field[2] = tl.y0 / g_gameH; cc.field[3] = tl.y1 / g_gameH;
        if (tl.front) {
            cc.frontOn[0] = 1;
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++) cc.front[r * 4 + c] = tl.toFront[r * 3 + c];
        }
        cc.bg[0] = ((g_set.tableColor >> 16) & 255) / 255.0f;
        cc.bg[1] = ((g_set.tableColor >> 8) & 255) / 255.0f;
        cc.bg[2] = (g_set.tableColor & 255) / 255.0f;
        cc.bg[3] = (float)g_set.tableBg;
        cc.fx = g_set.tableFx ? 1.0f : 0.0f;
        static LARGE_INTEGER t0, f;
        LARGE_INTEGER now;
        if (!t0.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
        QueryPerformanceCounter(&now);
        cc.time = (float)fmod((double)(now.QuadPart - t0.QuadPart) / f.QuadPart, 3600.0);
    }
    if (SUCCEEDED(g_ctx->Map(g_cbComp, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &cc, sizeof(cc)); g_ctx->Unmap(g_cbComp, 0); }
    D3D11_VIEWPORT full = { 0, 0, (float)g_rtW, (float)g_rtH, 0, 1 };
    g_ctx->RSSetViewports(1, &full);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_vsFull, nullptr, 0);
    g_ctx->PSSetShader(g_psComposite, nullptr, 0);
    g_ctx->PSSetConstantBuffers(2, 1, &g_cbComp);
    g_ctx->PSSetShaderResources(0, 1, &g_sceneSrv);
    g_ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none[1] = {};
    g_ctx->PSSetShaderResources(0, 1, none);   // the scene is a render target again next frame
    // Whole hand cards over the split view.
    if (tl.active && !table::Hand().empty()) {
        g_ctx->OMSetBlendState(g_blend, nullptr, 0xFFFFFFFF);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_ctx->VSSetShader(g_vsHand, nullptr, 0);
        g_ctx->PSSetShader(g_psHand, nullptr, 0);
        g_ctx->VSSetConstantBuffers(3, 1, &g_cbHand);
        g_ctx->PSSetConstantBuffers(3, 1, &g_cbHand);
        for (const table::HandCard& c : table::Hand()) {
            ID3D11ShaderResourceView* cardTex = pack::Get(c.atom->hd);
            if (!cardTex) continue;
            HandCB hc = { { c.rect[0], c.rect[1], c.rect[2], c.rect[3] }, { (float)g_rtW, (float)g_rtH },
                          tl.amount * tl.amount, (float)c.atom->hd->rot };
            if (SUCCEEDED(g_ctx->Map(g_cbHand, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &hc, sizeof(hc)); g_ctx->Unmap(g_cbHand, 0); }
            g_ctx->PSSetShaderResources(2, 1, &cardTex);
            g_ctx->Draw(4, 0);
        }
        g_ctx->PSSetShaderResources(2, 1, none);
    }
    // The game's cursor picture on top: with cursor=hd always, at the mouse as
    // it is now (the engine draws nothing, main.cpp); otherwise only over a
    // whole hand card in the 3D view, where the engine's is hidden.
    const GameCursor& gc = CurrentGameCursor();
    float hc[5];   // engine x, y; screen x, y; screen pixels per engine pixel
    bool place = false;
    if (g_set.hdCursor) {
        place = CursorAnchor(hc[2], hc[3], hc[0], hc[1]);
        hc[4] = ow / g_gameW;
    } else if (tl.bubble) {
        memcpy(hc, tl.handCursor, sizeof hc);
        place = true;
    }
    ID3D11ShaderResourceView* sprite = place && gc.hd && gc.frame >= frameNo - 2 ? pack::Get(gc.hd) : nullptr;
    if (sprite) {
        static std::unordered_map<const std::vector<uint8_t>*, ID3D11ShaderResourceView*> masks;
        if (!g_noMask) { uint8_t z[4] = {}; g_noMask = CreateTexture(z, 1, 1); }
        ID3D11ShaderResourceView* mask = g_noMask;
        if (gc.mask && g_set.systemCursor) {
            ID3D11ShaderResourceView*& mt = masks[gc.mask];
            if (!mt) {
                std::vector<uint8_t> rgba((size_t)gc.w * gc.h * 4);
                for (int i = 0; i < gc.w * gc.h; i++) rgba[i * 4 + 3] = ((*gc.mask)[i >> 3] >> (i & 7)) & 1 ? 255 : 0;
                mt = CreateTexture(rgba.data(), gc.w, gc.h);
            }
            if (mt) mask = mt;
        }
        float r[4] = { hc[2] + (gc.x - hc[0]) * hc[4], hc[3] + (gc.y - hc[1]) * hc[4] };
        r[2] = r[0] + gc.w * hc[4]; r[3] = r[1] + gc.h * hc[4];
        float over = r[2] - g_rtW;   // keep a label on the screen (over a hand card)
        if (over > 0 && !g_set.hdCursor) { r[0] -= over; r[2] -= over; }
        HandCB hb = { { r[0], r[1], r[2], r[3] }, { (float)g_rtW, (float)g_rtH }, -1, 0 };
        Upload(g_cbHand, &hb, sizeof(hb));
        g_ctx->OMSetBlendState(g_blend, nullptr, 0xFFFFFFFF);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_ctx->VSSetShader(g_vsHand, nullptr, 0);
        g_ctx->PSSetShader(g_psSprite, nullptr, 0);
        g_ctx->VSSetConstantBuffers(3, 1, &g_cbHand);
        g_ctx->PSSetConstantBuffers(3, 1, &g_cbHand);
        g_ctx->PSSetShaderResources(2, 1, &sprite);
        g_ctx->PSSetShaderResources(7, 1, &mask);
        g_ctx->Draw(4, 0);
        g_ctx->PSSetShaderResources(2, 1, none);
        g_ctx->PSSetShaderResources(7, 1, none);
    }
    if (frameNo % 300 == 0) logf("frame %ld: %zu layers, %d drawn, %d loading", frameNo, layers.size(), drawn, waiting);
    // Testing: the first frames of the first few overlays in the 3D view.
    static int overlays;
    if (g_set.debug && overlays < 4 && (tl.overlayAge == 0 || tl.overlayAge == 2 || tl.overlayAge == 5)) {
        SaveShot(frameNo);
        if (tl.overlayAge == 5) overlays++;
    }
    if (std::find(g_set.shots.begin(), g_set.shots.end(), frameNo) != g_set.shots.end()) {
        SaveShot(frameNo);
        // The original frame, for comparison.
        wchar_t path[MAX_PATH];
        swprintf_s(path, L"%spocrender_shot_%ld_orig.bmp", g_gameDir, frameNo);
        FILE* f = nullptr;
        if (!_wfopen_s(&f, path, L"wb") && f) {
            BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(54 + g_gameW * g_gameH * 4), 0, 0, 54 };
            BITMAPINFOHEADER ih = { sizeof(ih), g_gameW, -g_gameH, 1, 32, BI_RGB };
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            for (int y = 0; y < g_gameH; y++) fwrite(frame + (ptrdiff_t)y * stride, 4, g_gameW, f);
            fclose(f);
        }
    }
    HRESULT pr = g_swap->Present(g_set.vsync ? 1 : 0, 0);
    static bool reported;
    if (FAILED(pr) && !reported) {
        reported = true;
        logf("Present FAILED 0x%08lx (device removed: 0x%08lx)", (unsigned long)pr, (unsigned long)g_dev->GetDeviceRemovedReason());
    }
}

} // namespace gpu
