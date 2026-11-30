#!/usr/bin/env python3
"""砚（Yan）局域网控制工具 —— 纯标准库，不依赖 bleak。

为什么有这个：砚是桌面设备，Wi-Fi 常连、位置固定，控制的主通道走 HTTP 比蓝牙可靠
（蓝牙只能在它醒着且你走近时用）。命令语义与 BLE 通道完全一致——两者共用设备端同一个
命令队列，所以这里能做的，BLE 也能做，反之亦然。

用法：
    python http_control.py --host 192.168.1.50 status
    python http_control.py --host 192.168.1.50 page schedule
    python http_control.py --host 192.168.1.50 goto 2026-12-05 --view day
    python http_control.py --host 192.168.1.50 key down
    python http_control.py --host 192.168.1.50 refresh
    python http_control.py --host 192.168.1.50 sleep
    python http_control.py --host 192.168.1.50 pair          # 仅 AP 模式可用

配对码（6 位）：
    首次开机生成，存在设备 NVS 里，并打印在串口日志（`Control pairing code generated: ...`）。
    AP 传图模式下可以用 `pair` 命令取。也可用 --token 直接给，或写进 ~/.yan-token。
"""

import argparse
import json
import pathlib
import sys
import urllib.error
import urllib.parse
import urllib.request

TOKEN_FILE = pathlib.Path.home() / ".yan-token"
DEFAULT_TIMEOUT = 6.0


def load_token(explicit=None):
    if explicit:
        return explicit.strip()
    try:
        return TOKEN_FILE.read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def save_token(token):
    try:
        TOKEN_FILE.write_text(token.strip(), encoding="utf-8")
        return True
    except OSError:
        return False


def request(host, path, method="GET", body=None, token=None, timeout=DEFAULT_TIMEOUT):
    url = f"http://{host}{path}"
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    if token:
        headers["X-Control-Token"] = token
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode("utf-8", errors="replace")
    except urllib.error.URLError as exc:
        return None, f"connection failed: {exc.reason}"
    except TimeoutError:
        return None, "timeout"


def pretty(raw):
    try:
        return json.dumps(json.loads(raw), ensure_ascii=False, indent=2)
    except (ValueError, TypeError):
        return raw


def cmd_status(args, token):
    query = urllib.parse.urlencode({"cmd": "status", "token": token})
    code, raw = request(args.host, f"/api/control?{query}", token=token, timeout=args.timeout)
    if code is None:
        print(raw, file=sys.stderr)
        return 2
    print(pretty(raw))
    return 0 if code == 200 else 1


def cmd_help(args, token):
    query = urllib.parse.urlencode({"cmd": "help", "token": token})
    code, raw = request(args.host, f"/api/control?{query}", token=token, timeout=args.timeout)
    if code is None:
        print(raw, file=sys.stderr)
        return 2
    print(pretty(raw))
    return 0 if code == 200 else 1


def cmd_pair(args, _token):
    code, raw = request(args.host, "/api/pair", timeout=args.timeout)
    if code is None:
        print(raw, file=sys.stderr)
        return 2
    print(pretty(raw))
    if code == 200:
        try:
            tok = json.loads(raw).get("token", "")
        except ValueError:
            tok = ""
        if tok and save_token(tok):
            print(f"\n配对码已保存到 {TOKEN_FILE}", file=sys.stderr)
    return 0 if code == 200 else 1


def send_command(args, token, body):
    code, raw = request(args.host, "/api/control", method="POST", body=body,
                        token=token, timeout=args.timeout)
    if code is None:
        print(raw, file=sys.stderr)
        return 2
    print(pretty(raw))
    return 0 if code == 200 else 1


def build_parser():
    p = argparse.ArgumentParser(
        description="砚（Yan）局域网控制：命令语义与 BLE 通道一致",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__.split("用法：")[1] if "用法：" in __doc__ else None,
    )
    p.add_argument("--host", required=True, help="设备在局域网的地址，例如 192.168.1.50")
    p.add_argument("--token", help="6 位配对码（默认读 ~/.yan-token）")
    p.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT, help="HTTP 超时秒数")
    sub = p.add_subparsers(dest="command", required=True)

    sub.add_parser("status", help="读取当前页面/日期/日程数/电量")
    sub.add_parser("help", help="让设备吐出支持的命令")
    sub.add_parser("pair", help="从 AP 模式设备取配对码并保存")
    sub.add_parser("refresh", help="强制整屏刷新（四色全刷，约 25 秒）")
    sub.add_parser("sleep", help="立刻进入深睡")

    sp = sub.add_parser("page", help="切换页面")
    sp.add_argument("name", choices=["schedule", "calendar", "gallery", "settings"])

    sk = sub.add_parser("key", help="模拟按键")
    sk.add_argument("name", choices=["up", "down", "boot", "boot_long"])

    sg = sub.add_parser("goto", help="跳到指定日期")
    sg.add_argument("date", help="YYYY-MM-DD")
    sg.add_argument("--view", choices=["day", "month", "detail"], default="day")
    return p


def main(argv=None):
    args = build_parser().parse_args(argv)
    token = load_token(args.token)

    if args.command == "pair":
        return cmd_pair(args, token)
    if args.command == "status":
        if not token:
            print("缺少配对码：先跑 pair（AP 模式）或用 --token", file=sys.stderr)
            return 2
        return cmd_status(args, token)
    if args.command == "help":
        if not token:
            print("缺少配对码：先跑 pair（AP 模式）或用 --token", file=sys.stderr)
            return 2
        return cmd_help(args, token)

    if not token:
        print("缺少配对码：先跑 pair（AP 模式）或用 --token", file=sys.stderr)
        return 2

    if args.command == "page":
        return send_command(args, token, {"cmd": "page", "page": args.name})
    if args.command == "key":
        return send_command(args, token, {"cmd": "key", "key": args.name})
    if args.command == "goto":
        return send_command(args, token, {"cmd": "goto", "date": args.date, "view": args.view})
    if args.command in ("refresh", "sleep"):
        return send_command(args, token, {"cmd": args.command})

    print(f"未知命令: {args.command}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
