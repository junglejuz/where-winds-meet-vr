// vrkit - colours and switches of the painted menu skin (vrkit_menu_skin). Fill one per game so the settings
// panel looks like the game's own interface. Defaults = "ink": charcoal, ivory, muted gold (Where Winds Meet).
#pragma once

namespace vrkit { namespace menu {

struct Theme {
    // colours as 0xRRGGBB
    unsigned panel      = 0x171718;   // panel base
    unsigned panelLift  = 0x343332;   // glow at the top of the panel (set = panel for a flat one)
    unsigned panelShade = 0x080809;   // darkening towards the bottom and the sides
    unsigned title      = 0xECE8DE;   // title, current page, selected value
    unsigned text       = 0xD6D2C9;   // row labels and values
    unsigned dim        = 0x928F88;   // other pages, status line, control hints
    unsigned faint      = 0x605E5A;   // dividers, config key, "off" markers
    unsigned help       = 0xB0ACA4;   // help text
    unsigned accent     = 0xD6AC66;   // selected row's label, markers, underline, value bar
    unsigned accentDeep = 0xA88042;   // glow behind the selected row
    unsigned selected   = 0x09090A;   // tile behind the selected row
    unsigned tag        = 0x983228;   // "restart" tag
    unsigned keyBox     = 0x3E3D3B;   // key-hint squares
    unsigned keyText    = 0xECE8DE;
    // shape
    enum Marker { Diamond, Circle, Square, None };
    Marker marker = Diamond;          // title emblem and On/Off markers
    bool brushStreaks = true;         // faint dry-brush streaks on the panel and brushed dividers
    bool italicNumbers = true;        // numbers and the status line in the italic face
    float titleScale = 1.38f;         // title size relative to fontPx
};

} }
