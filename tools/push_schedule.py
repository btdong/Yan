#!/usr/bin/env python3
"""向 NOTE4C 日程固件推送日程数据（仅用标准库）。

用法：
  python push_schedule.py --host 192.168.1.50 push events.json
  python push_schedule.py --host 192.168.1.50 push --ics calendar.ics
  python push_schedule.py --host 192.168.1.50 list
  python push_schedule.py --host 192.168.1.50 summary
  python push_schedule.py --host 192.168.1.50 add --date 2026-11-30 \
      --time 09:30 --title "开庭" --category hearing --location "某某法院"
  python push_schedule.py --host 192.168.1.50 delete --id <event-id>
  python push_schedule.py --host 192.168.1.50 clear

events.json 格式：
  [{"id":"h1","date":"2026-11-30","time":"09:30","title":"开庭",
    "category":"hearing","location":"某某法院","note":"带证据原件"}]

category 可选：general / hearing / deadline / meeting / reminder
颜色映射：hearing=红，deadline/reminder=黄，其余=黑。

设备端必须已连接 Wi-Fi 且开启局域网服务（设置页查看 IP）。
"""

import argparse
import json
import re
import sys
import urllib.error
import urllib.parse
import urllib.request

CATEGORY_MAP = {
    "general": 0,
    "hearing": 1,
    "deadline": 2,
    "meeting": 3,
    "reminder": 4,
}


def api(host, path="", method="GET", payload=None):
    url = f"http://{host}/api/events{path}"
    data = None
    headers = {}
    if payload is not None:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            body = resp.read().decode("utf-8")
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"HTTP {exc.code}: {body}") from exc
    except urllib.error.URLError as exc:
        raise RuntimeError(f"无法连接 {host}: {exc.reason}") from exc
    try:
        return json.loads(body)
    except json.JSONDecodeError:
        return {"raw": body}


def guess_category(text):
    if any(k in text for k in ("开庭", "庭审", "听证", "询问", "调解")):
        return 1
    if any(k in text for k in ("截止", "期限", "到期", "递交", "举证期限")):
        return 2
    if any(k in text for k in ("会议", "会谈", "洽谈")):
        return 3
    if any(k in text for k in ("提醒", "备忘")):
        return 4
    return 0


def normalize(raw):
    """把宽松的 JSON 条目转成设备端字段。"""
    out = {}
    date = str(raw.get("date", ""))
    m = re.match(r"^(\d{4})-(\d{1,2})-(\d{1,2})$", date)
    if not m:
        raise ValueError(f"日期格式错误: {date!r}，应为 YYYY-MM-DD")
    out["year"], out["month"], out["day"] = map(int, m.groups())

    tm = str(raw.get("time", ""))
    if tm and re.match(r"^\d{1,2}:\d{2}$", tm):
        out["hour"], out["minute"] = map(int, tm.split(":"))
    else:
        out["hour"] = out["minute"] = -1

    out["title"] = str(raw.get("title", "")).strip()
    if not out["title"]:
        raise ValueError("title 不能为空")
    out["location"] = str(raw.get("location", ""))
    out["note"] = str(raw.get("note", ""))
    out["id"] = str(raw.get("id") or f"ev-{date}-{out['title'][:8]}")

    cat = raw.get("category")
    if cat is None or str(cat) == "general":
        # ICS 通常不带分类，按标题关键词自动着色
        out["category"] = guess_category(out["title"] + out["note"])
    else:
        out["category"] = CATEGORY_MAP.get(str(cat), guess_category(out["title"] + out["note"]))
    out["done"] = bool(raw.get("done", False))
    return out


def parse_ics(path):
    """解析 ICS VEVENT，只取 DTSTART（日期或本地时间）。"""
    with open(path, "r", encoding="utf-8-sig", errors="replace") as fh:
        text = fh.read()
    text = re.sub(r"\r?\n[ \t]", "", text)  # 折叠行还原

    events = []
    for block in re.findall(r"BEGIN:VEVENT(.*?)END:VEVENT", text, re.S):
        fields = {}
        for line in block.strip().splitlines():
            if ":" not in line:
                continue
            key, value = line.split(":", 1)
            key = key.split(";")[0]
            fields[key] = value.strip()

        dt = fields.get("DTSTART", "")
        m = re.match(r"^(\d{4})(\d{2})(\d{2})(?:T(\d{2})(\d{2})(\d{2})?Z?)?$", dt)
        if not m:
            continue
        y, mo, d, hh, mm = m.group(1), m.group(2), m.group(3), m.group(4), m.group(5)
        summary = fields.get("SUMMARY", "").replace("\\,", ",").replace("\\n", " ")
        events.append({
            "id": fields.get("UID", f"ics-{y}{mo}{d}-{hash(summary) & 0xfffffff}"),
            "date": f"{y}-{mo}-{d}",
            "time": f"{hh}:{mm}" if hh and mm else "",
            "title": summary or "无标题",
            "location": fields.get("LOCATION", "").replace("\\,", ","),
            "note": fields.get("DESCRIPTION", "").replace("\\n", " ").replace("\\,", ","),
            "category": "general",  # 由 guess_category 按标题推断
        })
    return events


def cmd_push(args):
    if args.ics:
        raw_events = parse_ics(args.ics)
    else:
        with open(args.file, "r", encoding="utf-8-sig") as fh:
            raw_events = json.load(fh)
    events = [normalize(e) for e in raw_events]
    result = api(args.host, method="POST", payload={"events": events})
    if not result.get("ok"):
        raise RuntimeError(f"设备拒绝: {result}")
    print(f"已推送 {len(events)} 条日程，设备版本 v{result.get('version')}")


def cmd_list(args):
    result = api(args.host)
    print(f"共 {result.get('count')} 条，版本 v{result.get('version')}")
    for e in result.get("events", []):
        tm = f"{e.get('hour'):02d}:{e.get('minute'):02d}" if e.get("hour", -1) >= 0 else "全天"
        print(f"  [{e['id']}] {e['year']}-{e['month']:02d}-{e['day']:02d} {tm} "
              f"{e['title']}  {e.get('location', '')}")


def main():
    parser = argparse.ArgumentParser(description="NOTE4C 日程推送工具")
    parser.add_argument("--host", required=True, help="设备 IP，例如 192.168.1.50")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("push", help="全量替换日程")
    p.add_argument("file", nargs="?", help="events.json 路径")
    p.add_argument("--ics", help="从 ICS 日历文件导入")
    p.set_defaults(func=cmd_push)

    p = sub.add_parser("list", help="列出设备上的日程")
    p.set_defaults(func=cmd_list)

    p = sub.add_parser("summary", help="查看条目数与版本")
    p.set_defaults(func=lambda a: print(api(a.host, "/summary")))

    p = sub.add_parser("add", help="新增单条")
    p.add_argument("--date", required=True)
    p.add_argument("--time", default="")
    p.add_argument("--title", required=True)
    p.add_argument("--category", default="general")
    p.add_argument("--location", default="")
    p.add_argument("--note", default="")
    def do_add(a):
        ev = normalize(vars(a))
        result = api(a.host, method="POST", payload={"event": ev})
        print("已添加" if result.get("ok") else f"失败: {result}")
    p.set_defaults(func=do_add)

    p = sub.add_parser("delete", help="按 id 删除")
    p.add_argument("--id", required=True)
    def do_delete(a):
        result = api(a.host, f"?id={urllib.parse.quote(a.id)}", method="DELETE")
        print("已删除" if result.get("ok") else f"失败: {result}")
    p.set_defaults(func=do_delete)

    p = sub.add_parser("clear", help="清空全部日程")
    def do_clear(a):
        result = api(a.host, method="POST", payload={"events": []})
        print("已清空" if result.get("ok") else f"失败: {result}")
    p.set_defaults(func=do_clear)

    args = parser.parse_args()
    try:
        args.func(args)
    except (RuntimeError, ValueError, OSError, json.JSONDecodeError) as exc:
        print(f"错误: {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
