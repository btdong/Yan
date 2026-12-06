#include "font.h"

#include <cstring>

namespace yan {
namespace {

// 1bpp 位图每行占用的字节数
inline int Stride(int box_w) {
    return (box_w + 7) >> 3;
}

}  // namespace

uint32_t Utf8Next(const char** pp) {
    const auto* p = reinterpret_cast<const uint8_t*>(*pp);
    if (*p == 0) return 0;

    uint32_t c = 0;
    int len = 0;

    if (*p < 0x80) {
        c = *p;
        len = 1;
    } else if ((*p & 0xE0) == 0xC0) {
        c = *p & 0x1F;
        len = 2;
    } else if ((*p & 0xF0) == 0xE0) {
        c = *p & 0x0F;
        len = 3;
    } else if ((*p & 0xF8) == 0xF0) {
        c = *p & 0x07;
        len = 4;
    } else {
        *pp += 1;
        return 0xFFFD;
    }

    for (int i = 1; i < len; ++i) {
        if ((p[i] & 0xC0) != 0x80) {
            *pp += 1;
            return 0xFFFD;   // 非法续字节，只前进一格，避免死循环
        }
        c = (c << 6) | (p[i] & 0x3F);
    }

    *pp += len;
    return c;
}

const Font* LookupGlyph(const Font* font, uint32_t cp, Glyph& out) {
    for (const Font* f = font; f != nullptr; f = f->next) {
        if (!f->codepoints || f->count == 0) continue;

        // 码位表升序，二分
        int lo = 0;
        int hi = f->count - 1;
        while (lo <= hi) {
            const int mid = (lo + hi) / 2;
            const uint16_t v = f->codepoints[mid];
            if (v == cp) {
                out = f->glyphs[mid];
                return f;
            }
            if (v < cp) {
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
    }
    return nullptr;
}

int MeasureText(const char* utf8, const Font* font) {
    if (!utf8 || !font) return 0;
    int width = 0;
    const char* p = utf8;
    while (*p) {
        const uint32_t cp = Utf8Next(&p);
        if (cp == 0) break;
        if (cp == '\n') continue;
        Glyph g{};
        if (LookupGlyph(font, cp, g)) {
            width += g.adv_w;
        } else {
            width += font->line_height / 2;   // 缺字按半个字高推进，别让文字叠在一起
        }
    }
    return width;
}

int MeasureTextN(const char* utf8, size_t len, const Font* font) {
    if (!utf8 || !font) return 0;
    int width = 0;
    const char* p = utf8;
    const char* end = utf8 + len;
    while (p < end && *p) {
        const uint32_t cp = Utf8Next(&p);
        if (cp == 0 || cp == '\n') continue;
        Glyph g{};
        if (LookupGlyph(font, cp, g)) {
            width += g.adv_w;
        } else {
            width += font->line_height / 2;
        }
    }
    return width;
}

int DrawText(Canvas& canvas, int x, int y_top, const char* utf8, const Font* font, Color2 color) {
    if (!utf8 || !font) return 0;

    int cursor = x;
    const char* p = utf8;
    while (*p) {
        const uint32_t cp = Utf8Next(&p);
        if (cp == 0) break;
        if (cp == '\n') break;

        Glyph g{};
        const Font* owner = LookupGlyph(font, cp, g);
        if (!owner) {
            cursor += font->line_height / 2;
            continue;
        }

        // 行盒对齐：调用方传的 y 是"这一行文字的顶部"。
        // 字形顶端 = 行顶 + 行盒内的上留白 - ofs_y - box_h，其中上留白 = line_height - base_line。
        // 直接用 y + (LH - BL) - ofs_y - box_h 会让字形整体高于 y（本例高 9 像素），
        // 状态栏这种贴着屏幕顶边的行就会被裁掉上半截。
        // 这里把字形在行盒里垂直居中：上留白 = (line_height - box_h)/2 + ofs_y 的修正。
        const int gy = y_top + (owner->line_height - g.box_h) / 2 - g.ofs_y;
        const uint8_t* bmp = owner->bitmap + g.bitmap_ofs;

        // 位图是"位流"排布：每个字形占 ceil(box_w*box_h/8) 字节，
        // 第 row 行第 col 位在 (row*box_w + col) 处，行间没有字节对齐填充。
        // 以前按 Stride(box_w) 逐行对齐读取，与字库实际排布不符，
        // 结果是整屏汉字错位、看起来像花屏（标点/窄字恰好碰对，所以不易发现）。
        for (int row = 0; row < g.box_h; ++row) {
            for (int col = 0; col < g.box_w; ++col) {
                const int bit = row * g.box_w + col;
                const bool on = (bmp[bit >> 3] >> (7 - (bit & 7))) & 1;
                if (on) canvas.Pixel(cursor + g.ofs_x + col, gy + row, color);
            }
        }

        cursor += g.adv_w;
    }
    return cursor - x;
}

int DrawTextEllipsized(Canvas& canvas, int x, int y_top, const char* utf8, const Font* font,
                       Color2 color, int max_width) {
    if (!utf8 || !font) return 0;
    if (MeasureText(utf8, font) <= max_width) {
        return DrawText(canvas, x, y_top, utf8, font, color);
    }

    // 省略号本身要占宽度，先留出来
    Glyph dot{};
    const int ellipsis_w = LookupGlyph(font, 0x2026, dot) ? dot.adv_w : font->line_height / 2;

    int cursor = x;
    int used = 0;
    const char* p = utf8;

    while (*p) {
        const uint32_t cp = Utf8Next(&p);
        if (cp == 0 || cp == '\n') break;

        Glyph g{};
        const Font* owner = LookupGlyph(font, cp, g);
        const int adv = owner ? g.adv_w : font->line_height / 2;

        if (used + adv + ellipsis_w > max_width) break;
        used += adv;

        if (!owner) {
            cursor += adv;
            continue;
        }

        const int gy = y_top + (owner->line_height - g.box_h) / 2 - g.ofs_y;
        const uint8_t* bmp = owner->bitmap + g.bitmap_ofs;
        // 同 DrawText：字库是位流排布，行间无字节对齐填充
        for (int row = 0; row < g.box_h; ++row) {
            for (int col = 0; col < g.box_w; ++col) {
                const int bit = row * g.box_w + col;
                const bool on = (bmp[bit >> 3] >> (7 - (bit & 7))) & 1;
                if (on) canvas.Pixel(cursor + g.ofs_x + col, gy + row, color);
            }
        }
        cursor += adv;
    }

    // GB2312 字体通常没有 U+2026，退化成三个点号
    if (LookupGlyph(font, 0x2026, dot)) {
        DrawText(canvas, cursor, y_top, "\xE2\x80\xA6", font, color);
        cursor += ellipsis_w;
    } else {
        const int w3 = DrawText(canvas, cursor, y_top, "...", font, color);
        cursor += w3;
    }

    return cursor - x;
}

int WrapText(const char* utf8, const Font* font, int max_width, char lines[][96], int max_lines) {
    if (!utf8 || !font || max_lines <= 0) return 0;

    int line_count = 0;
    int line_len = 0;
    int line_width = 0;

    const char* p = utf8;
    while (*p && line_count < max_lines) {
        const char* before = p;
        const uint32_t cp = Utf8Next(&p);
        if (cp == 0) break;

        if (cp == '\n') {
            lines[line_count][line_len] = '\0';
            ++line_count;
            line_len = 0;
            line_width = 0;
            continue;
        }

        Glyph g{};
        const Font* owner = LookupGlyph(font, cp, g);
        const int adv = owner ? g.adv_w : font->line_height / 2;

        // 首字放不下也要塞，否则死循环
        if (line_width + adv > max_width && line_len > 0) {
            lines[line_count][line_len] = '\0';
            ++line_count;
            if (line_count >= max_lines) break;
            line_len = 0;
            line_width = 0;
        }

        const size_t bytes = static_cast<size_t>(p - before);
        if (line_len + bytes < 95) {
            memcpy(&lines[line_count][line_len], before, bytes);
            line_len += static_cast<int>(bytes);
            lines[line_count][line_len] = '\0';
        }
        line_width += adv;
    }

    if (line_count < max_lines && line_len > 0) {
        lines[line_count][line_len] = '\0';
        ++line_count;
    }
    return line_count;
}

}  // namespace yan
