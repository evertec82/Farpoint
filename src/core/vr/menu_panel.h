// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace Core::Vr::MenuPanel {

/// The VR settings panel the headset shows (smooth turning speed, anti-aliasing, DLSS mode,
/// sharpening),
/// drawn on the CPU: a picture of Width by Height, four bytes a pixel (red, green, blue,
/// alpha), with the colour already multiplied by the alpha and encoded for an sRGB image.
constexpr int Width = 800;
constexpr int Height = 524;

/// The lowest, highest and standard turning speed, and the step, in percent of the title's own.
constexpr int MinPercent = 20;
constexpr int MaxPercent = 300;
constexpr int StepPercent = 10;
constexpr int GamePercent = 100;

/// Sharpening, in percent of the most there is, and its step.
constexpr int MaxSharpenPercent = 100;
constexpr int SharpenStepPercent = 5;

enum class Row { TurnSpeed, AntiAliasing, DlssMode, Sharpening, Count };

/// DLSS with DLAA chosen, as FarpointDlss::Quality has it: DLAA (no upscaling), then the
/// upscaling modes.
constexpr int DlssModes = 5;

/// Anti-aliasing as FarpointDlss::Mode has it: the game's FXAA, DLAA, the motion view.
enum class AntiAliasing { GameFxaa = 0, Dlaa = 1, MotionView = 2 };

struct State {
    int turn_percent{GamePercent};
    AntiAliasing anti_aliasing{AntiAliasing::GameFxaa};
    int dlss_mode{};
    int sharpen_percent{};
    Row selected{Row::TurnSpeed};
    bool restart_needed{}; ///< a saved choice takes effect at the next start
};

namespace Detail {

// A 5 by 7 font: '#' is ink.
struct Glyph {
    char c;
    std::array<std::string_view, 7> rows;
};

inline const Glyph* Find(char c) {
    static const Glyph Glyphs[] = {
        {' ', {".....", ".....", ".....", ".....", ".....", ".....", "....."}},
        {'A', {".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}},
        {'B', {"####.", "#...#", "#...#", "####.", "#...#", "#...#", "####."}},
        {'C', {".###.", "#...#", "#....", "#....", "#....", "#...#", ".###."}},
        {'D', {"###..", "#..#.", "#...#", "#...#", "#...#", "#..#.", "###.."}},
        {'E', {"#####", "#....", "#....", "####.", "#....", "#....", "#####"}},
        {'F', {"#####", "#....", "#....", "####.", "#....", "#....", "#...."}},
        {'G', {".###.", "#...#", "#....", "#.###", "#...#", "#...#", ".####"}},
        {'H', {"#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}},
        {'I', {".###.", "..#..", "..#..", "..#..", "..#..", "..#..", ".###."}},
        {'J', {"..###", "...#.", "...#.", "...#.", "...#.", "#..#.", ".##.."}},
        {'K', {"#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#"}},
        {'L', {"#....", "#....", "#....", "#....", "#....", "#....", "#####"}},
        {'M', {"#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#"}},
        {'N', {"#...#", "#...#", "##..#", "#.#.#", "#..##", "#...#", "#...#"}},
        {'O', {".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."}},
        {'P', {"####.", "#...#", "#...#", "####.", "#....", "#....", "#...."}},
        {'Q', {".###.", "#...#", "#...#", "#...#", "#.#.#", "#..#.", ".##.#"}},
        {'R', {"####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#"}},
        {'S', {".####", "#....", "#....", ".###.", "....#", "....#", "####."}},
        {'T', {"#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."}},
        {'U', {"#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."}},
        {'V', {"#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.."}},
        {'W', {"#...#", "#...#", "#...#", "#.#.#", "#.#.#", "#.#.#", ".#.#."}},
        {'X', {"#...#", "#...#", ".#.#.", "..#..", ".#.#.", "#...#", "#...#"}},
        {'Y', {"#...#", "#...#", ".#.#.", "..#..", "..#..", "..#..", "..#.."}},
        {'Z', {"#####", "....#", "...#.", "..#..", ".#...", "#....", "#####"}},
        {'0', {".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###."}},
        {'1', {"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###."}},
        {'2', {".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####"}},
        {'3', {"#####", "...#.", "..#..", "...#.", "....#", "#...#", ".###."}},
        {'4', {"...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#."}},
        {'5', {"#####", "#....", "####.", "....#", "....#", "#...#", ".###."}},
        {'6', {"..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###."}},
        {'7', {"#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..."}},
        {'8', {".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###."}},
        {'9', {".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.."}},
        {'%', {"##...", "##..#", "...#.", "..#..", ".#...", "#..##", "...##"}},
        {'<', {"...#.", "..#..", ".#...", "#....", ".#...", "..#..", "...#."}},
        {'>', {".#...", "..#..", "...#.", "....#", "...#.", "..#..", ".#..."}},
        {'/', {".....", "....#", "...#.", "..#..", ".#...", "#....", "....."}},
        {'-', {".....", ".....", ".....", "#####", ".....", ".....", "....."}},
        {'(', {"...#.", "..#..", ".#...", ".#...", ".#...", "..#..", "...#."}},
        {')', {".#...", "..#..", "...#.", "...#.", "...#.", "..#..", ".#..."}},
        {'.', {".....", ".....", ".....", ".....", ".....", ".##..", ".##.."}},
        {':', {".....", ".##..", ".##..", ".....", ".##..", ".##..", "....."}},
        {'=', {".....", ".....", "#####", ".....", "#####", ".....", "....."}},
        {'\'', {"..#..", "..#..", ".#...", ".....", ".....", ".....", "....."}},
    };
    for (const Glyph& glyph : Glyphs) {
        if (glyph.c == c) {
            return &glyph;
        }
    }
    return nullptr;
}

struct Colour {
    float r, g, b, a;
};

class Canvas {
public:
    explicit Canvas(std::vector<uint8_t>& pixels) : pixels{pixels} {
        pixels.assign(static_cast<size_t>(Width) * Height * 4, 0);
    }

    /// Lays `colour` over the pixel, covering `coverage` of it.
    void Blend(int x, int y, Colour colour, float coverage = 1.0f) {
        if (x < 0 || y < 0 || x >= Width || y >= Height) {
            return;
        }
        uint8_t* p = &pixels[(static_cast<size_t>(y) * Width + x) * 4];
        const float a = std::clamp(colour.a * coverage, 0.0f, 1.0f);
        const auto mix = [a](uint8_t below, float above) {
            return static_cast<uint8_t>(
                std::lround(std::clamp(above * a * 255.0f + below * (1.0f - a), 0.0f, 255.0f)));
        };
        p[0] = mix(p[0], colour.r);
        p[1] = mix(p[1], colour.g);
        p[2] = mix(p[2], colour.b);
        p[3] = static_cast<uint8_t>(
            std::lround(std::clamp(a * 255.0f + p[3] * (1.0f - a), 0.0f, 255.0f)));
    }

    /// A rectangle with corners rounded by `radius` (edges smoothed).
    void RoundRect(float x0, float y0, float x1, float y1, float radius, Colour colour) {
        for (int y = static_cast<int>(y0); y < static_cast<int>(std::ceil(y1)); ++y) {
            for (int x = static_cast<int>(x0); x < static_cast<int>(std::ceil(x1)); ++x) {
                const float px = x + 0.5f;
                const float py = y + 0.5f;
                const float cx = std::clamp(px, x0 + radius, x1 - radius);
                const float cy = std::clamp(py, y0 + radius, y1 - radius);
                const float distance = std::hypot(px - cx, py - cy);
                const float coverage = std::clamp(radius + 0.5f - distance, 0.0f, 1.0f);
                if (coverage > 0.0f) {
                    Blend(x, y, colour, coverage);
                }
            }
        }
    }

    /// The edge of such a rectangle, `thickness` wide, inside it.
    void RoundRectEdge(float x0, float y0, float x1, float y1, float radius, float thickness,
                       Colour colour) {
        const auto coverage_of = [](float px, float py, float ax, float ay, float bx, float by,
                                    float r) {
            const float cx = std::clamp(px, ax + r, bx - r);
            const float cy = std::clamp(py, ay + r, by - r);
            return std::clamp(r + 0.5f - std::hypot(px - cx, py - cy), 0.0f, 1.0f);
        };
        const float inner = std::max(radius - thickness, 0.0f);
        for (int y = static_cast<int>(y0); y < static_cast<int>(std::ceil(y1)); ++y) {
            for (int x = static_cast<int>(x0); x < static_cast<int>(std::ceil(x1)); ++x) {
                const float px = x + 0.5f;
                const float py = y + 0.5f;
                const float coverage =
                    coverage_of(px, py, x0, y0, x1, y1, radius) -
                    coverage_of(px, py, x0 + thickness, y0 + thickness, x1 - thickness,
                                y1 - thickness, inner);
                if (coverage > 0.0f) {
                    Blend(x, y, colour, coverage);
                }
            }
        }
    }

    void Circle(float cx, float cy, float radius, Colour colour) {
        RoundRect(cx - radius, cy - radius, cx + radius, cy + radius, radius, colour);
    }

    static int TextWidth(std::string_view text, int scale) {
        return text.empty() ? 0 : static_cast<int>(text.size()) * 6 * scale - scale;
    }

    void Text(int x, int y, std::string_view text, int scale, Colour colour) {
        for (const char c : text) {
            if (const Glyph* glyph = Find(c)) {
                for (int row = 0; row < 7; ++row) {
                    for (int column = 0; column < 5; ++column) {
                        if (glyph->rows[row][column] != '#') {
                            continue;
                        }
                        for (int dy = 0; dy < scale; ++dy) {
                            for (int dx = 0; dx < scale; ++dx) {
                                Blend(x + column * scale + dx, y + row * scale + dy, colour);
                            }
                        }
                    }
                }
            }
            x += 6 * scale;
        }
    }

    void CentredText(int y, std::string_view text, int scale, Colour colour) {
        Text((Width - TextWidth(text, scale)) / 2, y, text, scale, colour);
    }

private:
    std::vector<uint8_t>& pixels;
};

} // namespace Detail

/// Draws the panel for `state` into `pixels`. `bgra`: blue and red swapped, for an image in
/// that order.
inline void Draw(std::vector<uint8_t>& pixels, const State& state, bool bgra) {
    using Detail::Colour;
    Detail::Canvas canvas{pixels};
    constexpr Colour Back{0.08f, 0.08f, 0.08f, 0.68f};
    constexpr Colour Edge{0.78f, 0.78f, 0.78f, 0.85f};
    constexpr Colour Chosen{0.36f, 0.68f, 1.0f, 0.16f};
    constexpr Colour ChosenEdge{0.36f, 0.68f, 1.0f, 0.9f};
    constexpr Colour White{1.0f, 1.0f, 1.0f, 1.0f};
    constexpr Colour Grey{0.62f, 0.62f, 0.62f, 1.0f};
    constexpr Colour Track{0.30f, 0.30f, 0.30f, 0.95f};
    constexpr Colour Fill{0.36f, 0.68f, 1.0f, 1.0f};
    constexpr Colour FillDim{0.36f, 0.52f, 0.70f, 1.0f};

    canvas.RoundRect(0.0f, 0.0f, Width, Height, 18.0f, Back);
    canvas.RoundRectEdge(0.0f, 0.0f, Width, Height, 18.0f, 3.0f, Edge);
    canvas.CentredText(18, "VR SETTINGS", 4, White);

    constexpr int RowTop = 62;
    constexpr int RowStep = 104;
    constexpr int RowHeight = 96;
    constexpr float Left = 60.0f;
    constexpr float Right = Width - 60.0f;

    const auto value_text = [&](int top, std::string_view text, Colour colour) {
        canvas.Text(Width - 44 - Detail::Canvas::TextWidth(text, 3), top + 16, text, 3, colour);
    };
    const auto slider = [&](int top, int value, int low, int high, int mark, Colour fill) {
        const float middle = static_cast<float>(top) + 68.0f;
        const auto place = [&](int v) {
            return Left + (Right - Left) * static_cast<float>(std::clamp(v, low, high) - low) /
                              static_cast<float>(high - low);
        };
        canvas.RoundRect(Left, middle - 6.0f, Right, middle + 6.0f, 6.0f, Track);
        const float at = place(value);
        canvas.RoundRect(Left, middle - 6.0f, at, middle + 6.0f, 6.0f, fill);
        if (mark >= low) {
            const float m = place(mark);
            canvas.RoundRect(m - 2.0f, middle - 14.0f, m + 2.0f, middle + 14.0f, 2.0f, Grey);
        }
        canvas.Circle(at, middle, 13.0f, White);
    };
    const auto percent = [](int value) {
        char text[16];
        const int written = std::snprintf(text, sizeof(text), "%d%%", value);
        return std::string(text, static_cast<size_t>(std::max(written, 0)));
    };

    for (int row = 0; row < static_cast<int>(Row::Count); ++row) {
        const int top = RowTop + row * RowStep;
        const bool selected = static_cast<int>(state.selected) == row;
        if (selected) {
            canvas.RoundRect(16.0f, top, Width - 16.0f, top + RowHeight, 12.0f, Chosen);
            canvas.RoundRectEdge(16.0f, top, Width - 16.0f, top + RowHeight, 12.0f, 2.0f,
                                 ChosenEdge);
        }
        const Colour label = selected ? White : Grey;
        switch (static_cast<Row>(row)) {
        case Row::TurnSpeed:
            canvas.Text(44, top + 16, "SMOOTH TURN SPEED", 3, label);
            value_text(top,
                       state.turn_percent == GamePercent ? "100% (GAME'S OWN)"
                                                         : percent(state.turn_percent),
                       label);
            slider(top, state.turn_percent, MinPercent, MaxPercent, GamePercent, Fill);
            break;
        case Row::AntiAliasing: {
            canvas.Text(44, top + 16, "ANTI-ALIASING", 3, label);
            if (state.anti_aliasing == AntiAliasing::MotionView) {
                value_text(top, "MOTION VIEW", label);
            }
            constexpr std::array<std::string_view, 2> Names{"GAME'S FXAA", "DLAA"};
            constexpr float PillWidth = 300.0f;
            constexpr float Gap = 40.0f;
            float x = (Width - 2.0f * PillWidth - Gap) / 2.0f;
            for (int choice = 0; choice < 2; ++choice) {
                const bool on = static_cast<int>(state.anti_aliasing) == choice;
                const float y0 = static_cast<float>(top) + 48.0f;
                const float y1 = y0 + 38.0f;
                if (on) {
                    canvas.RoundRect(x, y0, x + PillWidth, y1, 19.0f, Fill);
                } else {
                    canvas.RoundRect(x, y0, x + PillWidth, y1, 19.0f, Track);
                }
                const std::string_view name = Names[choice];
                canvas.Text(
                    static_cast<int>(x + (PillWidth - Detail::Canvas::TextWidth(name, 3)) / 2.0f),
                    static_cast<int>(y0) + 9, name, 3, on ? White : Grey);
                x += PillWidth + Gap;
            }
            break;
        }
        case Row::DlssMode: {
            const bool with_dlaa = state.anti_aliasing != AntiAliasing::GameFxaa;
            canvas.Text(44, top + 16, "DLSS MODE", 3, label);
            if (!with_dlaa) {
                value_text(top, "(DLAA ONLY)", label);
            }
            constexpr std::array<std::string_view, DlssModes> Names{"DLAA", "QUALITY", "BALANCED",
                                                                    "PERFORMANCE", "ULTRA PERF"};
            constexpr float PillWidth = 132.0f;
            constexpr float Gap = 13.0f;
            float x = 44.0f;
            for (int choice = 0; choice < DlssModes; ++choice) {
                const bool on = state.dlss_mode == choice;
                const float y0 = static_cast<float>(top) + 50.0f;
                const float y1 = y0 + 32.0f;
                canvas.RoundRect(x, y0, x + PillWidth, y1, 16.0f,
                                 on ? (with_dlaa ? Fill : FillDim) : Track);
                const std::string_view name = Names[choice];
                canvas.Text(
                    static_cast<int>(x + (PillWidth - Detail::Canvas::TextWidth(name, 2)) / 2.0f),
                    static_cast<int>(y0) + 9, name, 2, on ? White : Grey);
                x += PillWidth + Gap;
            }
            break;
        }
        case Row::Sharpening: {
            const bool with_dlaa = state.anti_aliasing != AntiAliasing::GameFxaa;
            canvas.Text(44, top + 16, "SHARPENING", 3, label);
            std::string value =
                state.sharpen_percent == 0 ? std::string("OFF") : percent(state.sharpen_percent);
            if (!with_dlaa) {
                value += " (DLAA ONLY)";
            }
            value_text(top, value, label);
            slider(top, state.sharpen_percent, 0, MaxSharpenPercent, -1,
                   with_dlaa ? Fill : FillDim);
            break;
        }
        case Row::Count:
            break;
        }
    }

    if (state.restart_needed) {
        constexpr Colour Amber{1.0f, 0.74f, 0.25f, 1.0f};
        canvas.CentredText(Height - 32, "CHANGE SAVED: RESTART FARPOINT TO APPLY IT", 2, Amber);
    } else {
        canvas.CentredText(Height - 32, "UP/DOWN: CHOOSE   LEFT/RIGHT: CHANGE   INSERT: CLOSE", 2,
                           Grey);
    }

    if (bgra) {
        for (size_t i = 0; i < pixels.size(); i += 4) {
            std::swap(pixels[i], pixels[i + 2]);
        }
    }
}

} // namespace Core::Vr::MenuPanel
