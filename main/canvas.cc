#include "canvas.h"

#include <algorithm>

namespace yan {

void Canvas::Clear(Color2 c) {
    const uint8_t v = c & 0x03;
    const uint8_t pattern = static_cast<uint8_t>((v << 6) | (v << 4) | (v << 2) | v);
    // 按画布实际面积算，不写死屏幕常量，这样换成局部画布也不会越界
    const int bytes = (width_ * 2 / 8) * height_;
    uint8_t* p = fb_;
    for (int i = 0; i < bytes; ++i) p[i] = pattern;
}

void Canvas::Pixel(int x, int y, Color2 c) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    const int idx = Index(x, y);
    const int shift = 6 - ((x & 3) << 1);
    fb_[idx] = static_cast<uint8_t>((fb_[idx] & ~(0x03 << shift)) | ((c & 0x03) << shift));
}

Color2 Canvas::GetPixel(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return kWhite;
    const int idx = Index(x, y);
    const int shift = 6 - ((x & 3) << 1);
    return static_cast<Color2>((fb_[idx] >> shift) & 0x03);
}

void Canvas::HLine(int x, int y, int w, Color2 c) {
    if (y < 0 || y >= height_) return;
    const int x0 = std::max(0, x);
    const int x1 = std::min(width_, x + w);
    for (int i = x0; i < x1; ++i) Pixel(i, y, c);
}

void Canvas::VLine(int x, int y, int h, Color2 c) {
    if (x < 0 || x >= width_) return;
    const int y0 = std::max(0, y);
    const int y1 = std::min(height_, y + h);
    for (int i = y0; i < y1; ++i) Pixel(x, i, c);
}

void Canvas::FillRect(int x, int y, int w, int h, Color2 c) {
    for (int row = y; row < y + h; ++row) HLine(x, row, w, c);
}

void Canvas::RectOutline(int x, int y, int w, int h, Color2 c, int thickness) {
    for (int t = 0; t < thickness; ++t) {
        HLine(x + t, y + t, w - 2 * t, c);
        HLine(x + t, y + h - 1 - t, w - 2 * t, c);
        VLine(x + t, y + t, h - 2 * t, c);
        VLine(x + w - 1 - t, y + t, h - 2 * t, c);
    }
}

void Canvas::RoundRect(int x, int y, int w, int h, int radius, Color2 c) {
    radius = std::min(radius, std::min(w, h) / 2);
    if (radius <= 0) {
        FillRect(x, y, w, h, c);
        return;
    }

    // 逐像素做距离场判定。400×300 全屏是 12 万次比较，一次全刷完全无感，
    // 换来的是"绝不会画出缺口"的确定性——比逐行铺横线好调试得多。
    for (int row = y; row < y + h; ++row) {
        for (int col = x; col < x + w; ++col) {
            int dx = 0;
            int dy = 0;
            if (col < x + radius) {
                dx = (x + radius) - col;
            } else if (col >= x + w - radius) {
                dx = col - (x + w - radius - 1);
            }
            if (row < y + radius) {
                dy = (y + radius) - row;
            } else if (row >= y + h - radius) {
                dy = row - (y + h - radius - 1);
            }
            if (dx * dx + dy * dy <= radius * radius) Pixel(col, row, c);
        }
    }
}

void Canvas::RoundRectOutline(int x, int y, int w, int h, int radius, Color2 c, int thickness) {
    radius = std::min(radius, std::min(w, h) / 2);
    if (radius <= 0) {
        RectOutline(x, y, w, h, c, thickness);
        return;
    }

    const int inner_x = x + thickness;
    const int inner_y = y + thickness;
    const int inner_w = w - 2 * thickness;
    const int inner_h = h - 2 * thickness;
    const int inner_r = std::max(0, radius - thickness);

    // 圆角矩形内的判定：直边区域不受限，四角比到圆心距离
    auto inside = [](int col, int row, int rx, int ry, int rw, int rh, int r) {
        if (rw <= 0 || rh <= 0) return false;
        if (col < rx || row < ry || col >= rx + rw || row >= ry + rh) return false;
        if (r <= 0) return true;
        int dx = 0;
        int dy = 0;
        if (col < rx + r) {
            dx = (rx + r) - col;
        } else if (col >= rx + rw - r) {
            dx = col - (rx + rw - r - 1);
        }
        if (row < ry + r) {
            dy = (ry + r) - row;
        } else if (row >= ry + rh - r) {
            dy = row - (ry + rh - r - 1);
        }
        return dx * dx + dy * dy <= r * r;
    };

    // 外形之内、内形之外 = 描边。不动任何背景像素。
    for (int row = y; row < y + h; ++row) {
        for (int col = x; col < x + w; ++col) {
            if (inside(col, row, x, y, w, h, radius) &&
                !inside(col, row, inner_x, inner_y, inner_w, inner_h, inner_r)) {
                Pixel(col, row, c);
            }
        }
    }
}

void Canvas::InvertRect(int x, int y, int w, int h) {
    const int x0 = std::max(0, x);
    const int x1 = std::min(width_, x + w);
    const int y0 = std::max(0, y);
    const int y1 = std::min(height_, y + h);
    for (int row = y0; row < y1; ++row) {
        for (int col = x0; col < x1; ++col) {
            const int idx = Index(col, row);
            const int shift = 6 - ((col & 3) << 1);
            const uint8_t v = static_cast<uint8_t>((fb_[idx] >> shift) & 0x03);
            const uint8_t inv = static_cast<uint8_t>(v ^ 0x01);
            fb_[idx] = static_cast<uint8_t>((fb_[idx] & ~(0x03 << shift)) | (inv << shift));
        }
    }
}

void Canvas::HLineDashed(int x, int y, int w, Color2 c, int dash, int gap) {
    const int period = dash + gap;
    if (period <= 0) return;
    for (int i = 0; i < w; ++i) {
        if ((i % period) < dash) Pixel(x + i, y, c);
    }
}

}  // namespace yan
