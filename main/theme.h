// 视觉常量
//
// 400×300 的屏没有"差不多"的余地，所有边距都写死在这里，改版式只改这一处。

#pragma once

namespace yan {
namespace Theme {

inline constexpr int kStatusBarY = 0;
inline constexpr int kStatusBarH = 26;

inline constexpr int kMargin = 10;
inline constexpr int kLineGap = 4;

// 日程卡片
inline constexpr int kCardHeight = 48;
inline constexpr int kCardGap = 4;
inline constexpr int kCardRadius = 4;

// 月历格子
inline constexpr int kCellWidth = 52;
inline constexpr int kCellHeight = 32;


}  // namespace Theme
}  // namespace yan
