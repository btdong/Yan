// 2bpp 画布
//
// 直接在 Epd 的帧缓冲上操作，不经过任何中间图层。
// 颜色编码与面板一致：0=黑 1=白 2=黄 3=红。
//
// 注意反转的巧处：这四种编码按位异或 1 正好得到「黑↔白、黄↔红」，
// 所以列表选中态的反白就是 `v ^ 1`，不需要查表。

#pragma once

#include <cstdint>

#include "board_config.h"

namespace yan {

enum Color2 : uint8_t {
    kBlack = 0,
    kWhite = 1,
    kYellow = 2,
    kRed = 3,
};

class Canvas {
public:
    Canvas(uint8_t* fb, int width = kScreenWidth, int height = kScreenHeight)
        : fb_(fb), width_(width), height_(height) {}

    int width() const { return width_; }
    int height() const { return height_; }

    void Clear(Color2 c);
    void Pixel(int x, int y, Color2 c);
    Color2 GetPixel(int x, int y) const;

    void HLine(int x, int y, int w, Color2 c);
    void VLine(int x, int y, int h, Color2 c);
    void FillRect(int x, int y, int w, int h, Color2 c);
    void RectOutline(int x, int y, int w, int h, Color2 c, int thickness = 1);
    void RoundRect(int x, int y, int w, int h, int radius, Color2 c);
    void RoundRectOutline(int x, int y, int w, int h, int radius, Color2 c, int thickness = 1);

    // 把一块区域反白（黑↔白、黄↔红）
    void InvertRect(int x, int y, int w, int h);

    // 虚线，用于"今天"标记这类需要弱化的视觉
    void HLineDashed(int x, int y, int w, Color2 c, int dash = 3, int gap = 3);

private:
    inline int Index(int x, int y) const {
        return y * (width_ * 2 / 8) + (x >> 2);
    }

    uint8_t* fb_;
    int width_;
    int height_;
};

}  // namespace yan
