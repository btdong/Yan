"""把 lv_font_conv 生成的 .c 转成砚自己的极简字体格式

关键点：码位不能拿"索引 = 码位"凑。lvgl 用 cmaps 描述映射，且混用四种类型：

  FORMAT0_TINY    连续范围，gid = glyph_id_start + (cp - range_start)
  FORMAT0_FULL    连续范围 + glyph_id_ofs_list，0xFFFF 表示该码位缺字
  SPARSE_TINY     离散码位，unicode_list[i] 给出码位，gid = glyph_id_start + i
  SPARSE_FULL     离散码位 + ofs_list

另外 glyph_dsc[0] 是 id=0 的保留项，必须跳过。

用法：
  python gen_font.py <输入.c> <输出.c> <变量名> [line_height] [base_line]
"""

import re
import sys
from pathlib import Path

CMAP_TINY0 = "LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY"
CMAP_FULL0 = "LV_FONT_FMT_TXT_CMAP_FORMAT0_FULL"
CMAP_SPARSE_TINY = "LV_FONT_FMT_TXT_CMAP_SPARSE_TINY"
CMAP_SPARSE_FULL = "LV_FONT_FMT_TXT_CMAP_SPARSE_FULL"


def parse_bitmap(text):
    m = re.search(r"glyph_bitmap\[\]\s*=\s*\{(.*?)\n\};", text, re.S)
    if not m:
        raise SystemExit("找不到 glyph_bitmap[]")
    return [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{1,2})", m.group(1))]


def parse_dsc(text):
    m = re.search(r"glyph_dsc\[\]\s*=\s*\{(.*?)\n\};", text, re.S)
    if not m:
        raise SystemExit("找不到 glyph_dsc[]")
    entries = []
    for item in re.finditer(r"\{([^}]*)\}", m.group(1)):
        fields = {}
        for kv in re.finditer(r"\.(\w+)\s*=\s*(-?\d+)", item.group(1)):
            fields[kv.group(1)] = int(kv.group(2))
        if "bitmap_index" in fields:
            entries.append(fields)
    return entries


def parse_cmaps(text):
    m = re.search(r"cmaps\[\]\s*=\s*\{(.*?)\n\};", text, re.S)
    if not m:
        raise SystemExit("找不到 cmaps[]")
    items = []
    for blk in re.finditer(r"\{([^{}]*)\}", m.group(1)):
        body = blk.group(1)
        d = {}
        for kv in re.finditer(r"\.(\w+)\s*=\s*([^,\n]+)", body):
            k = kv.group(1)
            v = kv.group(2).strip()
            if v.startswith("LV_FONT_FMT_TXT_CMAP_"):
                d[k] = v
            elif v == "NULL":
                d[k] = None
            elif re.fullmatch(r"-?\d+", v):
                d[k] = int(v)
            else:
                d[k] = v
        if "range_start" in d:
            items.append(d)
    return items


def _to_int(s):
    s = s.strip()
    if s.lower().startswith("0x"):
        return int(s, 16)
    return int(s, 10)   # 带前导零的十进制，int(s, 0) 会误判


def parse_named_arrays(text):
    """收集 unicode_list_N / glyph_id_ofs_list_N 这些辅助数组"""
    arrays = {}
    pattern = r"const\s+uint(?:8|16)_t\s+(\w+)\[\]\s*=\s*\{(.*?)\};"
    for m in re.finditer(pattern, text, re.S):
        name = m.group(1)
        arrays[name] = [_to_int(x) for x in re.findall(r"0x[0-9a-fA-F]+|\d+", m.group(2))]
    return arrays


def build_cp_to_gid(cmaps, arrays):
    """lvgl 按 cmap 顺序查找，先命中者优先，所以这里必须 setdefault"""
    cp2gid = {}
    for c in cmaps:
        t = c.get("type")
        rs = c.get("range_start", 0)
        rl = c.get("range_length", 0)
        gs = c.get("glyph_id_start", 0)

        ul = arrays.get(c["unicode_list"]) if c.get("unicode_list") else None
        ol = arrays.get(c["glyph_id_ofs_list"]) if c.get("glyph_id_ofs_list") else None

        if t == CMAP_TINY0:
            for i in range(rl):
                cp2gid.setdefault(rs + i, gs + i)
        elif t == CMAP_FULL0:
            # LVGL 语义：ofs == 0 表示该码位没有字形；否则 gid = gs + ofs - 1
            for i in range(rl):
                if ol is None or i >= len(ol):
                    continue
                ofs = ol[i]
                if ofs != 0:
                    cp2gid.setdefault(rs + i, gs + ofs - 1)
        elif t == CMAP_SPARSE_TINY:
            # unicode_list 存的是相对 range_start 的偏移，不是绝对码位
            for i, rel in enumerate(ul or []):
                cp2gid.setdefault(rs + rel, gs + i)
        elif t == CMAP_SPARSE_FULL:
            for i, rel in enumerate(ul or []):
                if ol is None or i >= len(ol):
                    continue
                ofs = ol[i]
                if ofs != 0:
                    cp2gid.setdefault(rs + rel, gs + ofs - 1)
    return cp2gid


def main():
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)

    src = Path(sys.argv[1])
    dst = Path(sys.argv[2])
    var = sys.argv[3]

    text = src.read_text(encoding="utf-8", errors="ignore")
    bitmap = parse_bitmap(text)
    dsc = parse_dsc(text)
    cmaps = parse_cmaps(text)
    arrays = parse_named_arrays(text)

    size = int(re.search(r"\*\s*Size:\s*(\d+)\s*px", text).group(1))
    bpp = int(re.search(r"\*\s*Bpp:\s*(\d+)", text).group(1))

    line_height = int(sys.argv[4]) if len(sys.argv) > 4 else size + 2
    base_line = int(sys.argv[5]) if len(sys.argv) > 5 else size

    cp2gid = build_cp_to_gid(cmaps, arrays)
    gid2cp = {}
    for cp, gid in cp2gid.items():
        if gid not in gid2cp:
            gid2cp[gid] = cp

    # 逐字形取度量。adv_w 在 lvgl 里是 1/16 像素定点数，这里换回像素。
    rows = []
    for gid in range(1, len(dsc)):
        if gid not in gid2cp:
            continue
        d = dsc[gid]
        rows.append((
            gid2cp[gid],
            d.get("adv_w", 0) // 16,
            d.get("bitmap_index", 0),
            d.get("box_w", 0),
            d.get("box_h", 0),
            d.get("ofs_x", 0),
            d.get("ofs_y", 0),
        ))

    rows.sort(key=lambda r: r[0])

    out = [
        f"// 由 tools/gen_font.py 从 {src.name} 生成，勿手工编辑",
        f"// {size}px / {bpp}bpp / {len(rows)} 字形 / 位图 {len(bitmap)} 字节",
        "",
        '#include "font.h"',
        "",
        "namespace yan {",
        "// 三张表只在本文件使用：static 保持内部链接（同时避免被 --gc-sections 提前回收）。",
        "",
        f"static const uint8_t k{var}_bitmap[] = {{",
    ]
    for i in range(0, len(bitmap), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in bitmap[i:i + 16])
        out.append(f"    {chunk},")
    out.append("};")
    out.append("")

    out.append(f"static const Glyph k{var}_glyphs[] = {{")
    for cp, adv, ofs, bw, bh, ox, oy in rows:
        out.append(f"    {{{adv}, {ofs}, {bw}, {bh}, {ox}, {oy}}},  // U+{cp:04X}")
    out.append("};")
    out.append("")

    out.append(f"static const uint16_t k{var}_cps[] = {{")
    for i in range(0, len(rows), 12):
        chunk = ", ".join(f"0x{r[0]:04x}" for r in rows[i:i + 12])
        out.append(f"    {chunk},")
    out.append("};")
    out.append("")
    out.append("}  // namespace")
    out.append("")
    # Font 对象必须定义在 namespace yan 这一层，不能落进上面的匿名 namespace：
    # 匿名 namespace 会给它内部链接，ui.cc 里的 extern 声明就链接不到。
    # 另外 C++ 顶层 const 对象默认也是内部链接（等价 static），必须显式写 extern，
    # 否则同样表现为 undefined reference to `yan::font_16`。
    out.append(f"extern const Font {var} = {{")    out.append(f"    k{var}_bitmap,")
    out.append(f"    k{var}_glyphs,")
    out.append(f"    k{var}_cps,")
    out.append(f"    static_cast<uint16_t>(sizeof(k{var}_glyphs) / sizeof(Glyph)),")
    out.append(f"    {bpp},")
    out.append(f"    {line_height},")
    out.append(f"    {base_line},")
    out.append("    nullptr,")
    out.append("};")
    out.append("")
    out.append("}  // namespace yan")
    out.append("")

    dst.write_text("\n".join(out), encoding="utf-8")

    # 抽样校验：几个必须存在的字符，advance 是否符合字号预期
    probe = {}
    for cp, adv, *_ in rows:
        if cp in (0x4E00, 0x0041, 0x0020):
            probe[chr(cp)] = adv
    print(f"{dst.name}: {len(rows)} 字形, 位图 {len(bitmap)} 字节, 字号 {size}px")
    print(f"  抽样 advance: {probe}")


if __name__ == "__main__":
    main()
