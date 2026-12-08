// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <vector>

namespace Core::Vr::MenuPanel {

/// The panel the headset shows for the smooth turning speed, drawn on the CPU: a picture of
/// Width by Height, four bytes a pixel (red, green, blue, alpha), with the colour already
/// multiplied by the alpha and encoded for an sRGB image.
constexpr int Width = 800;
constexpr int Height = 200;

/// The lowest, highest and standard speed, and the step, in percent of the title's own.
constexpr int MinPercent = 20;
constexpr int MaxPercent = 300;
constexpr int StepPercent = 10;
constexpr int GamePercent = 100;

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

/// Draws the panel for a speed of `percent` into `pixels`. `bgra`: blue and red swapped, for
/// an image in that order.
inline void Draw(std::vector<uint8_t>& pixels, int percent, bool bgra) {
    using Detail::Colour;
    Detail::Canvas canvas{pixels};
    constexpr Colour Back{0.08f, 0.08f, 0.08f, 0.68f};
    constexpr Colour Edge{0.78f, 0.78f, 0.78f, 0.85f};
    constexpr Colour White{1.0f, 1.0f, 1.0f, 1.0f};
    constexpr Colour Grey{0.62f, 0.62f, 0.62f, 1.0f};
    constexpr Colour Track{0.30f, 0.30f, 0.30f, 0.95f};
    constexpr Colour Fill{0.36f, 0.68f, 1.0f, 1.0f};

    canvas.RoundRect(0.0f, 0.0f, Width, Height, 18.0f, Back);
    canvas.RoundRectEdge(0.0f, 0.0f, Width, Height, 18.0f, 3.0f, Edge);

    canvas.CentredText(18, "SMOOTH TURN SPEED", 4, White);

    // The slider: arrows at its ends, a mark where the title's own speed is.
    constexpr float Left = 92.0f;
    constexpr float Right = Width - 92.0f;
    constexpr float Middle = 92.0f;
    const auto place = [&](int value) {
        return Left + (Right - Left) * static_cast<float>(value - MinPercent) /
                          static_cast<float>(MaxPercent - MinPercent);
    };
    canvas.Text(40, static_cast<int>(Middle) - 14, "<", 4, percent > MinPercent ? White : Grey);
    canvas.Text(Width - 40 - 20, static_cast<int>(Middle) - 14, ">", 4,
                percent < MaxPercent ? White : Grey);
    canvas.RoundRect(Left, Middle - 7.0f, Right, Middle + 7.0f, 7.0f, Track);
    const float at = place(std::clamp(percent, MinPercent, MaxPercent));
    canvas.RoundRect(Left, Middle - 7.0f, at, Middle + 7.0f, 7.0f, Fill);
    const float game = place(GamePercent);
    canvas.RoundRect(game - 2.0f, Middle - 16.0f, game + 2.0f, Middle + 16.0f, 2.0f, Grey);
    canvas.Circle(at, Middle, 15.0f, White);

    char value[16];
    const int written = std::snprintf(value, sizeof(value), "%d%%", percent);
    canvas.CentredText(116, std::string_view{value, static_cast<size_t>(std::max(written, 0))}, 5,
                       White);
    canvas.CentredText(166,
                       percent == GamePercent ? "THE GAME'S OWN SPEED    INSERT: CLOSE"
                                              : "LEFT / RIGHT: CHANGE    INSERT: CLOSE",
                       2, Grey);

    if (bgra) {
        for (size_t i = 0; i < pixels.size(); i += 4) {
            std::swap(pixels[i], pixels[i + 2]);
        }
    }
}

} // namespace Core::Vr::MenuPanel
