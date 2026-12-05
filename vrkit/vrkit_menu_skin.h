// vrkit - painted skin for the settings menu: panel, title with emblem, page words with an underline, rows with a
// highlighted tile, On/Off markers, value bar, key-hint boxes. Colours come from a Theme (vrkit_menu_theme.h), the
// lettering from up to three fonts. Platform independent (ImGui draw lists only), so it can be previewed off the
// game with tools/menu_preview.cpp.
#pragma once
#include <string>
#include <vector>
#include "imgui.h"
#include "vrkit_menu_theme.h"

namespace vrkit { namespace menu { namespace skin {

enum RowType { RowBool, RowNumber, RowChoice, RowAction };
struct Row {
    std::string label, value;
    RowType type = RowChoice;
    bool on = false;            // RowBool
    float frac = -1.f;          // RowNumber: position between min and max (0..1)
    bool restart = false;
};
struct Model {
    float W = 1280, H = 960, fontPx = 34, alpha = 0.94f;
    std::string title, status, help, key;
    std::vector<std::string> pages; int page = 0;
    std::vector<Row> rows; int sel = 0;
    Theme theme;
};
struct Fonts { ImFont* body = nullptr; ImFont* italic = nullptr; ImFont* title = nullptr; };

void Draw(ImDrawList* dl, const Model& m, const Fonts& f);

} } }
