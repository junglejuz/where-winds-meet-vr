#include "vrkit_menu_skin.h"
#include <algorithm>
#include <cmath>

namespace vrkit { namespace menu { namespace skin {
namespace {
ImU32 C(unsigned rgb, int a = 255) { return IM_COL32((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff, a); }
// palette of the frame being drawn (set at the top of Draw; the menu is drawn from one thread)
ImU32 kIvory, kText, kDim, kFaint, kHelp, kGold, kGoldDeep, kSeal, kKeyBox, kKeyText;
Theme::Marker g_marker = Theme::Diamond;
ImU32 A(ImU32 c, int a) { return (c & 0x00ffffffu) | ((ImU32)a << 24); }
ImVec2 Size(ImFont* f, float px, const std::string& s) { return f->CalcTextSizeA(px, 1e9f, 0.f, s.c_str()); }
void Text(ImDrawList* dl, ImFont* f, float px, float x, float y, ImU32 c, const std::string& s) { dl->AddText(f, px, ImVec2(floorf(x), floorf(y)), c, s.c_str()); }
// horizontal stroke that fades out towards both ends, like a dry brush line
void Stroke(ImDrawList* dl, float x0, float x1, float y, float th, ImU32 c, float peak = 0.3f) {
    float xm = x0 + (x1 - x0) * peak; ImU32 z = A(c, 0);
    dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(xm, y + th), z, c, c, z);
    dl->AddRectFilledMultiColor(ImVec2(xm, y), ImVec2(x1, y + th), c, z, z, c);
}
void Diamond(ImDrawList* dl, float cx, float cy, float r, ImU32 c, bool filled, float th = 2.f) {
    if (g_marker == Theme::None) return;
    if (g_marker == Theme::Circle) { if (filled) dl->AddCircleFilled(ImVec2(cx, cy), r * 0.82f, c, 24); else dl->AddCircle(ImVec2(cx, cy), r * 0.82f, c, 24, th); return; }
    if (g_marker == Theme::Square) { float q = r * 0.74f; if (filled) dl->AddRectFilled(ImVec2(cx - q, cy - q), ImVec2(cx + q, cy + q), c); else dl->AddRect(ImVec2(cx - q, cy - q), ImVec2(cx + q, cy + q), c, 0.f, 0, th); return; }
    ImVec2 p[4] = { {cx, cy - r}, {cx + r, cy}, {cx, cy + r}, {cx - r, cy} };
    if (filled) dl->AddConvexPolyFilled(p, 4, c); else dl->AddPolyline(p, 4, c, ImDrawFlags_Closed, th);
}
// small square with a key name, as the game labels its shortcuts
float KeyBox(ImDrawList* dl, ImFont* f, float px, float x, float y, float h, const char* key) {
    ImVec2 ts = Size(f, px, key); float w = (std::max)(h, ts.x + h * 0.5f);
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), kKeyBox);
    Text(dl, f, px, x + (w - ts.x) * 0.5f, y + (h - ts.y) * 0.5f - px * 0.03f, kKeyText, key);
    return w;
}
unsigned Hash(unsigned v) { v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16; return v; }
}

void Draw(ImDrawList* dl, const Model& m, const Fonts& fn) {
    const Theme& t = m.theme;
    kIvory = C(t.title); kText = C(t.text); kDim = C(t.dim); kFaint = C(t.faint); kHelp = C(t.help); kGold = C(t.accent); kGoldDeep = C(t.accentDeep);
    kSeal = C(t.tag); kKeyBox = C(t.keyBox); kKeyText = C(t.keyText); g_marker = t.marker;
    ImFont* fb = fn.body ? fn.body : ImGui::GetFont(); ImFont* fi = (fn.italic && t.italicNumbers) ? fn.italic : fb; ImFont* ft = fn.title ? fn.title : fb;
    const float W = m.W, H = m.H, px = m.fontPx, pad = px * 1.3f, small = px * 0.74f;
    const int a = (int)(m.alpha * 255.f);
    // ---- panel: base colour, lighter towards the top, darker towards the edges, a few dry brush streaks
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), C(t.panel, a));
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H * 0.34f), C(t.panelLift, a * 150 / 255), C(t.panelLift, a * 90 / 255), C(t.panel, 0), C(t.panel, 0));
    dl->AddRectFilledMultiColor(ImVec2(0, H * 0.6f), ImVec2(W, H), C(t.panelShade, 0), C(t.panelShade, 0), C(t.panelShade, 150), C(t.panelShade, 150));
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W * 0.12f, H), C(t.panelShade, 120), C(t.panelShade, 0), C(t.panelShade, 0), C(t.panelShade, 120));
    dl->AddRectFilledMultiColor(ImVec2(W * 0.88f, 0), ImVec2(W, H), C(t.panelShade, 0), C(t.panelShade, 120), C(t.panelShade, 120), C(t.panelShade, 0));
    if (t.brushStreaks) for (unsigned k = 0; k < 46; ++k) {
        unsigned h = Hash(k * 2654435761u + 17);
        float y = (h % 1000) / 1000.f * H, x0 = ((h >> 10) % 1000) / 1000.f * W * 0.8f - W * 0.1f, len = W * (0.18f + ((h >> 20) % 100) / 100.f * 0.5f);
        float th = 1.f + ((h >> 27) % 4);
        bool light = (h >> 31) & 1;
        Stroke(dl, x0, x0 + len, y, th, light ? C(t.title, 7) : IM_COL32(0, 0, 0, 34), 0.2f + ((h >> 5) % 60) / 100.f);
    }
    // ---- header: marker, title, status, brushed divider
    float y = pad * 0.8f;
    const float tpx = px * t.titleScale;
    const bool emblem = t.marker != Theme::None;
    float mcx = pad + px * 0.42f, mcy = y + tpx * 0.56f;
    Diamond(dl, mcx, mcy, px * 0.44f, kGold, false, 2.5f);
    Diamond(dl, mcx, mcy, px * 0.17f, kGold, true);
    Text(dl, ft, tpx, emblem ? pad + px * 1.25f : pad, y, kIvory, m.title);
    if (!m.status.empty()) { ImVec2 ts = Size(fi, small, m.status); Text(dl, fi, small, W - pad - ts.x, y + tpx - ts.y - px * 0.16f, kDim, m.status); }
    y += tpx * 1.28f;
    dl->AddRectFilled(ImVec2(pad, y), ImVec2(W - pad, y + 1.5f), A(kFaint, 150));
    if (t.brushStreaks) Stroke(dl, pad - px * 0.4f, pad + W * 0.42f, y - 1.f, 3.5f, A(kIvory, 190), 0.16f);
    y += px * 0.62f;
    // ---- pages: plain words, the current one ivory with a gold stroke under it; LB / RB boxes at the ends
    const float kb = px * 0.92f;
    float x = pad + KeyBox(dl, fb, small, pad, y + px * 0.12f, kb, "LB") + px * 0.7f;
    for (int p = 0; p < (int)m.pages.size(); ++p) {
        ImVec2 ts = Size(fb, px, m.pages[p]);
        bool cur = p == m.page;
        Text(dl, fb, px, x, y, cur ? kIvory : kDim, m.pages[p]);
        if (cur) Stroke(dl, x - px * 0.35f, x + ts.x + px * 0.35f, y + ts.y + px * 0.04f, 3.f, kGold, 0.5f);
        x += ts.x + px * 1.05f;
    }
    { ImVec2 ks = Size(fb, small, "RB"); float w = (std::max)(kb, ks.x + kb * 0.5f); KeyBox(dl, fb, small, W - pad - w, y + px * 0.12f, kb, "RB"); }
    y += px * 1.75f;
    // ---- rows
    const float rowH = px * 1.5f, listTop = y, footH = px * 5.5f, listBottom = H - footH;
    const int n = (int)m.rows.size();
    const int visible = (std::max)(1, (int)((listBottom - listTop) / rowH));
    const int first = (std::max)(0, (std::min)(m.sel - visible / 2, n - visible));
    for (int r = first; r < n && r < first + visible; ++r) {
        const Row& o = m.rows[r];
        const bool sel = r == m.sel;
        const float ry = listTop + (r - first) * rowH, ty = ry + (rowH - px * 1.2f) * 0.5f, cy = ry + rowH * 0.5f;
        if (sel) {
            dl->AddRectFilled(ImVec2(pad * 0.45f, ry + 2), ImVec2(W - pad * 0.45f, ry + rowH - 2), C(t.selected, 215));
            dl->AddRectFilledMultiColor(ImVec2(pad * 0.45f, ry + 2), ImVec2(pad * 0.45f + W * 0.36f, ry + rowH - 2), A(kGoldDeep, 62), A(kGoldDeep, 0), A(kGoldDeep, 0), A(kGoldDeep, 62));
            dl->AddRectFilled(ImVec2(pad * 0.45f, ry + 2), ImVec2(pad * 0.45f + 4, ry + rowH - 2), kGold);
        } else if (r > first) dl->AddRectFilled(ImVec2(pad, ry), ImVec2(W - pad, ry + 1), IM_COL32(255, 255, 255, 11));
        Text(dl, fb, px, pad, ty, sel ? kGold : kText, o.label);
        float right = W - pad;
        const float arrow = px * 0.26f;
        if (o.type == RowAction) {
            const char* rt = "Run"; ImVec2 ts = Size(fb, small, rt); float bw = ts.x + px * 1.5f, bh = px * 1.08f;
            ImVec2 b0(right - bw, cy - bh * 0.5f), b1(right, cy + bh * 0.5f);
            dl->AddRectFilled(b0, b1, sel ? A(kGoldDeep, 70) : IM_COL32(40, 40, 40, 200));
            dl->AddRect(b0, b1, sel ? kGold : kFaint, 0.f, 0, 1.5f);
            Text(dl, fb, small, b0.x + (bw - ts.x) * 0.5f, cy - ts.y * 0.5f - small * 0.03f, sel ? kIvory : kText, rt);
            right = b0.x;
        } else {
            ImFont* vf = o.type == RowNumber ? fi : fb;
            ImVec2 vs = Size(vf, px, o.value);
            if (sel) { right -= arrow; dl->AddTriangleFilled(ImVec2(right + arrow, cy), ImVec2(right, cy - arrow), ImVec2(right, cy + arrow), kGold); right -= px * 0.4f; }
            float vx = right - vs.x;
            Text(dl, vf, px, vx, ty, sel ? kIvory : kText, o.value);
            right = vx;
            if (o.type == RowBool) { right -= px * 0.55f; Diamond(dl, right, cy + px * 0.03f, px * 0.24f, o.on ? kGold : kFaint, o.on, 2.f); right -= px * 0.3f; }
            if (sel) { right -= px * 0.4f; dl->AddTriangleFilled(ImVec2(right - arrow, cy), ImVec2(right, cy + arrow), ImVec2(right, cy - arrow), kGold); right -= arrow; }
            if (o.type == RowNumber && o.frac >= 0.f && sel) {
                const float bw = px * 4.6f, bx1 = right - px * 0.7f, bx0 = bx1 - bw, f = (std::min)(1.f, (std::max)(0.f, o.frac));
                dl->AddRectFilled(ImVec2(bx0, cy - 1.5f), ImVec2(bx1, cy + 1.5f), IM_COL32(74, 73, 70, 255));
                dl->AddRectFilled(ImVec2(bx0, cy - 1.5f), ImVec2(bx0 + bw * f, cy + 1.5f), kGold);
                Diamond(dl, bx0 + bw * f, cy, px * 0.17f, kIvory, true);
                right = bx0;
            }
        }
        if (o.restart) {
            const char* rs = "restart"; ImVec2 ts = Size(fi, small, rs); float bw = ts.x + px * 0.6f, bh = px * 0.9f, bx1 = right - px * 0.7f;
            dl->AddRectFilled(ImVec2(bx1 - bw, cy - bh * 0.5f), ImVec2(bx1, cy + bh * 0.5f), kSeal);
            Text(dl, fi, small, bx1 - bw + px * 0.3f, cy - ts.y * 0.5f - small * 0.03f, kKeyText, rs);
        }
    }
    if (n == 0) Text(dl, fi, px, pad, listTop, kDim, "Nothing on this page");
    if (n > visible) {   // scroll rail
        const float rx = W - pad * 0.3f, h = visible * rowH, th = h * visible / n, t0 = listTop + (h - th) * first / (float)(n - visible);
        dl->AddRectFilled(ImVec2(rx, listTop), ImVec2(rx + 2, listTop + h), IM_COL32(70, 69, 66, 255));
        dl->AddRectFilled(ImVec2(rx - 1, t0), ImVec2(rx + 3, t0 + th), kGold);
    }
    // ---- help for the selected row, its config key, controls
    float hy = H - footH + px * 0.55f;
    dl->AddRectFilled(ImVec2(pad, hy - px * 0.4f), ImVec2(W - pad, hy - px * 0.4f + 1.5f), A(kFaint, 150));
    if (t.brushStreaks) Stroke(dl, W * 0.5f, W - pad + px * 0.4f, hy - px * 0.4f - 1.f, 3.f, A(kIvory, 120), 0.8f);
    const float hpx = px * 0.86f;
    if (!m.help.empty()) dl->AddText(fb, hpx, ImVec2(pad, hy), kHelp, m.help.c_str(), nullptr, W - pad * 2);
    const float fy = H - pad * 0.75f - kb;
    if (!m.key.empty()) { ImVec2 ts = Size(fi, small, m.key); Text(dl, fi, small, W - pad - ts.x, fy + (kb - ts.y) * 0.5f, kFaint, m.key); }
    x = pad;
    struct Hint { const char* k1; const char* k2; const char* what; };
    for (const Hint& hnt : { Hint{"A", nullptr, "Change"}, Hint{"Y", nullptr, "Undo"}, Hint{"LB", "RB", "Page"}, Hint{"B", nullptr, "Close"} }) {
        x += KeyBox(dl, fb, small, x, fy, kb, hnt.k1) + px * 0.14f;
        if (hnt.k2) x += KeyBox(dl, fb, small, x, fy, kb, hnt.k2) + px * 0.14f;
        x += px * 0.22f;
        ImVec2 ts = Size(fb, small, hnt.what);
        Text(dl, fb, small, x, fy + (kb - ts.y) * 0.5f - small * 0.03f, kDim, hnt.what);
        x += ts.x + px * 0.95f;
    }
}

} } }
