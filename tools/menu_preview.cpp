// Offline preview of the painted settings panel: builds one menu frame with vrkit_menu_skin and rasterises ImGui's
// draw data to a PPM (convert with Pillow / ImageMagick). Design the game's theme here, then test once in the game.
//   g++ -O2 -std=c++17 -Ivrkit -Ivrkit/third_party/imgui tools/menu_preview.cpp vrkit/vrkit_menu_skin.cpp \
//       vrkit/third_party/imgui/imgui.cpp vrkit/third_party/imgui/imgui_draw.cpp \
//       vrkit/third_party/imgui/imgui_tables.cpp vrkit/third_party/imgui/imgui_widgets.cpp -o menu_preview
//   ./menu_preview body.ttf italic.ttf title.ttf out.ppm [0|1|2]      ("-" = reuse the body face)
// Edit PreviewTheme() and the title below for the game.
#include "imgui.h"
#include "vrkit_menu_skin.h"
#include <cstdio>
#include <vector>
#include <fstream>
#include <cmath>
#include <cstdlib>
using namespace vrkit::menu::skin;
static vrkit::menu::Theme PreviewTheme() { vrkit::menu::Theme t; /* e.g. t.accent = 0x5AC8FA; t.marker = vrkit::menu::Theme::Circle; t.brushStreaks = false; */ return t; }
static const char* kTitle = "Where Winds Meet VR";
static std::vector<char> Load(const char* p) { std::ifstream f(p, std::ios::binary); return std::vector<char>((std::istreambuf_iterator<char>(f)), {}); }
int main(int argc, char** argv) {
    int W = 1280, H = 960; float px = 34;
    ImGui::CreateContext(); ImGuiIO& io = ImGui::GetIO(); io.IniFilename = nullptr; io.DisplaySize = ImVec2(W, H);
    if (argc < 5) { fprintf(stderr, "usage: menu_preview body.ttf italic.ttf|- title.ttf|- out.ppm [variant]\n"); return 1; }
    vrkit::menu::Theme theme = PreviewTheme();
    auto r = Load(argv[1]), i = Load(argv[2][0] == '-' ? argv[1] : argv[2]), m = Load(argv[3][0] == '-' ? argv[1] : argv[3]);
    if (r.empty() || i.empty() || m.empty()) { fprintf(stderr, "font file not found\n"); return 1; }
    ImFontConfig fc; fc.FontDataOwnedByAtlas = false;
    Fonts fn; fn.body = io.Fonts->AddFontFromMemoryTTF(r.data(), r.size(), px, &fc); fn.italic = io.Fonts->AddFontFromMemoryTTF(i.data(), i.size(), px, &fc); fn.title = io.Fonts->AddFontFromMemoryTTF(m.data(), m.size(), px * theme.titleScale, &fc);
    unsigned char* tex; int tw, th; io.Fonts->GetTexDataAsAlpha8(&tex, &tw, &th);
    int variant = argc > 5 ? atoi(argv[5]) : 0;
    Model md; md.theme = theme; md.title = kTitle; md.status = "34 fps | 1920x1080 per eye"; md.pages = { "View", "HUD", "Test", "Menu", "Advanced" };
    if (variant == 0) { md.page = 0; md.sel = 1;
        md.rows = { {"Render mode", "Native stereo", RowChoice}, {"World scale", "1.00", RowNumber, false, 0.095f}, {"Level horizon", "On", RowBool, true}, {"Reprojection", "Mod (recommended)", RowChoice},
                    {"Pose prediction (frames)", "1.00", RowNumber, false, 0.2f}, {"Recentre view (F9)", "", RowAction} };
        md.rows[0].restart = true;
        md.help = "1 = real-world scale for head movement and eye separation.\nLarger values exaggerate depth and head movement."; md.key = "WorldScale"; }
    else { md.page = 2; md.sel = variant == 1 ? 2 : 8;
        md.rows = { {"Head position in the game camera", "On", RowBool, true}, {"Camera position fix", "On", RowBool, true}, {"Right eye: own camera position", "Off", RowBool, false},
                    {"Right eye: no shift of camera-relative rows", "On", RowBool, true}, {"Right eye: per-object matrices", "On", RowBool, true}, {"Per-eye temporal history", "On", RowBool, true},
                    {"Eye separation scale", "1.00", RowNumber, false, 0.25f}, {"Culling margin", "1.1", RowNumber, false, 0.55f}, {"Write pictures (F11)", "", RowAction},
                    {"Extra row A", "On", RowBool, true}, {"Extra row B", "Off", RowBool, false}, {"Extra row C", "2", RowNumber, false, 0.3f} };
        md.help = variant == 1 ? "StereoPatchPosition. The right eye's camera position / camera matrices are\nmoved by the eye distance. Off = it keeps the left eye's." : "Writes both eye images and the HUD image into the mod folder\n(dumpNN_*.bmp). Use it while the picture is wrong."; }
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0)); ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("p", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground);
    Draw(ImGui::GetWindowDrawList(), md, fn);
    ImGui::End(); ImGui::PopStyleVar(2); ImGui::Render();
    // software rasteriser (premultiplied over a mid-grey "scene" so the panel's translucency shows)
    std::vector<float> fb(W * H * 3);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) { float* p = &fb[(y * W + x) * 3]; p[0] = 70 + 40 * sinf(x * 0.01f); p[1] = 95 + 30 * sinf(y * 0.013f); p[2] = 80; }
    ImDrawData* dd = ImGui::GetDrawData();
    for (int n = 0; n < dd->CmdListsCount; ++n) { const ImDrawList* cl = dd->CmdLists[n];
        for (const ImDrawCmd& c : cl->CmdBuffer) { for (unsigned t = 0; t + 2 < c.ElemCount; t += 3) {
            const ImDrawVert* v[3]; for (int k = 0; k < 3; ++k) v[k] = &cl->VtxBuffer[cl->IdxBuffer[c.IdxOffset + t + k] + c.VtxOffset];
            float minx = fminf(fminf(v[0]->pos.x, v[1]->pos.x), v[2]->pos.x), maxx = fmaxf(fmaxf(v[0]->pos.x, v[1]->pos.x), v[2]->pos.x), miny = fminf(fminf(v[0]->pos.y, v[1]->pos.y), v[2]->pos.y), maxy = fmaxf(fmaxf(v[0]->pos.y, v[1]->pos.y), v[2]->pos.y);
            float area = (v[1]->pos.x - v[0]->pos.x) * (v[2]->pos.y - v[0]->pos.y) - (v[2]->pos.x - v[0]->pos.x) * (v[1]->pos.y - v[0]->pos.y); if (fabsf(area) < 1e-6f) continue;
            for (int y = (int)fmaxf(0, floorf(miny)); y <= (int)fminf(H - 1, ceilf(maxy)); ++y) for (int x = (int)fmaxf(0, floorf(minx)); x <= (int)fminf(W - 1, ceilf(maxx)); ++x) {
                float pxx = x + 0.5f, pyy = y + 0.5f, w[3];
                for (int k = 0; k < 3; ++k) { const ImVec2& a = v[(k + 1) % 3]->pos; const ImVec2& b = v[(k + 2) % 3]->pos; w[k] = ((b.x - a.x) * (pyy - a.y) - (b.y - a.y) * (pxx - a.x)) / area; }
                if (w[0] < 0 || w[1] < 0 || w[2] < 0) continue;
                float u = 0, vv = 0, col[4] = { 0, 0, 0, 0 };
                for (int k = 0; k < 3; ++k) { u += w[k] * v[k]->uv.x; vv += w[k] * v[k]->uv.y; for (int ch = 0; ch < 4; ++ch) col[ch] += w[k] * ((v[k]->col >> (8 * ch)) & 0xff); }
                float fx = u * tw - 0.5f, fy = vv * th - 0.5f; int x0 = (int)floorf(fx), y0 = (int)floorf(fy); float ax = fx - x0, ay = fy - y0;
                auto T = [&](int xx, int yy) { xx = xx < 0 ? 0 : xx >= tw ? tw - 1 : xx; yy = yy < 0 ? 0 : yy >= th ? th - 1 : yy; return tex[yy * tw + xx] / 255.f; };
                float ta = (T(x0, y0) * (1 - ax) + T(x0 + 1, y0) * ax) * (1 - ay) + (T(x0, y0 + 1) * (1 - ax) + T(x0 + 1, y0 + 1) * ax) * ay;
                float al = col[3] / 255.f * ta; float* p = &fb[(y * W + x) * 3];
                for (int ch = 0; ch < 3; ++ch) p[ch] = p[ch] * (1 - al) + col[ch] * al;
            } } } }
    FILE* f = fopen(argv[4], "wb"); if (!f) return 1; fprintf(f, "P6 %d %d 255\n", W, H);
    for (float c : fb) fputc((int)fminf(255, fmaxf(0, c)), f); fclose(f); return 0;
}
