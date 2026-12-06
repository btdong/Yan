// 极简位图字体
//
// 目标：不依赖 LVGL，只保留"查字形 + 取位图"两件事。
//
// 格式由 tools/gen_font.py 从 lv_font_conv 的产物转换而来，字段刻意压到最小：
// 每个字 12 字节描述 + 位图，14600 个汉字约 700 KB。
//
// 支持 fallback 链：主字体缺字时顺着 next 继续找。生僻人名靠这个兜住。

#pragma once

#include <cstdint>

#include "canvas.h"

namespace yan {

struct Glyph {
    uint16_t adv_w;       // 前进宽度（像素）
    uint32_t bitmap_ofs;  // 在字体位图块内的字节偏移
    uint8_t box_w;
    uint8_t box_h;
    int8_t ofs_x;
    int8_t ofs_y;
};

struct Font {
    const uint8_t* bitmap;         // 位图块
    const Glyph* glyphs;           // 字形表，按码位升序
    const uint16_t* codepoints;    // 码位表，升序；与 glyphs 一一对应
    uint16_t count;
    uint8_t bpp;                   // 目前只支持 1
    uint8_t line_height;
    int8_t base_line;
    const Font* next;              // fallback
};

// 沿 fallback 链查找；命中时返回对应字体，否则 nullptr
const Font* LookupGlyph(const Font* font, uint32_t cp, Glyph& out);

// 文本度量与绘制。font 为空或不含任何字形时按"半个字高"推进，不会崩。
int MeasureText(const char* utf8, const Font* font);
int MeasureTextN(const char* utf8, size_t len, const Font* font);

// 从 (x, y_top) 开始画一行；返回实际绘制宽度。遇到换行符停止。
int DrawText(Canvas& canvas, int x, int y_top, const char* utf8, const Font* font, Color2 color);

// 超宽时截断并补省略号，返回实际宽度
int DrawTextEllipsized(Canvas& canvas, int x, int y_top, const char* utf8, const Font* font,
                       Color2 color, int max_width);

// 按宽度折行，结果写入 out，最多 max_lines 行；返回实际行数
int WrapText(const char* utf8, const Font* font, int max_width, char lines[][96], int max_lines);

// UTF-8 单字符解码，推进指针
uint32_t Utf8Next(const char** pp);

}  // namespace yan
