#!/usr/bin/env python3
"""
NOTE4C 蓝牙远程控制工具

通过 BLE 连接屏幕（广播名 InkScreen），发送控制命令并读取状态。
这是我（墨斗）在电脑端直接"指挥"这块屏的入口。

依赖：pip install bleak
用法：
    python ble_control.py scan                      # 扫描设备
    python ble_control.py status                    # 读状态快照
    python ble_control.py page schedule             # 切到日程页
    python ble_control.py key down                  # 模拟下键（翻日）
    python ble_control.py goto 2026-11-30 --view day  # 跳到指定日期
    python ble_control.py refresh                   # 强制刷屏
    python ble_control.py sleep                     # 立即深睡
    python ble_control.py watch                     # 订阅状态通知，实时打印

GATT 约定（与固件 ble_gatt_service.h 一致）：
    Service  0xF000
    0xF002   Control   Write (JSON 命令)
    0xF004   Status    Read / Notify (32 字节快照)
"""
import argparse
import asyncio
import struct
import sys
from contextlib import asynccontextmanager

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    print("缺少依赖：pip install bleak", file=sys.stderr)
    sys.exit(2)

SERVICE_UUID = "0000f000-0000-1000-8000-00805f9b34fb"
CTRL_UUID = "0000f002-0000-1000-8000-00805f9b34fb"
STATUS_UUID = "0000f004-0000-1000-8000-00805f9b34fb"
DEVICE_NAME = "InkScreen"

# 与固件 ble_control.h StatusSnapshot 布局一致
SNAPSHOT_FMT = "<2sBBBBHBBBBBBIBBB11s"
SNAPSHOT_SIZE = 32
PAGE_NAMES = {0: "Chat", 2: "Ebook", 3: "Wifi", 4: "Settings", 5: "Gallery",
              6: "Weather", 7: "News", 8: "WeatherDetail", 9: "PhotoDetail",
              10: "LifeBar", 11: "Almanac", 12: "Log", 13: "YearProgress",
              14: "Calendar", 15: "FontDebug", 16: "FontMetrics",
              17: "APTransfer", 18: "Schedule"}
VIEW_NAMES = {0: "day", 1: "month", 2: "detail"}
STATUS_NAMES = {0: "OK", 1: "InvalidJson", 2: "UnknownCmd", 3: "BadParam", 4: "Busy"}


def parse_snapshot(data: bytes) -> dict:
    if len(data) < SNAPSHOT_SIZE:
        return {"error": f"快照太短: {len(data)} < {SNAPSHOT_SIZE}"}
    f = struct.unpack(SNAPSHOT_FMT, data[:SNAPSHOT_SIZE])
    if f[0] != b"BC":
        return {"error": f"magic 不匹配: {f[0]!r}"}
    return {
        "last_status": STATUS_NAMES.get(f[2], str(f[2])),
        "page": PAGE_NAMES.get(f[3], str(f[3])),
        "page_id": f[3],
        "view": VIEW_NAMES.get(f[4], str(f[4])),
        "date": f"{f[5]:04d}-{f[6]:02d}-{f[7]:02d}",
        "events": f[8],
        "battery": f[9],
        "wifi": bool(f[10]),
        "ble": bool(f[11]),
        "schedule_version": f[12],
        "firmware": f"{f[13]}.{f[14]}.{f[15]}",
    }


@asynccontextmanager
async def connected(addr):
    """连接上下文：进入时协商 MTU，退出时断开。"""
    client = BleakClient(addr)
    await client.connect()
    try:
        try:
            await client.request_mtu(247)
        except Exception:
            pass  # 某些后端不支持显式 MTU 请求，忽略
        await asyncio.sleep(0.3)
        yield client
    finally:
        await client.disconnect()


async def find_device(address=None, timeout=8.0):
    if address:
        return address
    print(f"扫描 {DEVICE_NAME} ...", flush=True)
    devices = await BleakScanner.discover(timeout=timeout)
    for d in devices:
        if d.name and DEVICE_NAME.lower() in d.name.lower():
            print(f"找到设备: {d.name} [{d.address}]", flush=True)
            return d.address
    # 放宽匹配：有些系统读不到 name，列出所有供选择
    print("未找到按名称匹配的设备。附近设备：", flush=True)
    for d in devices:
        print(f"  {d.address}  {d.name or '(未知)'}", flush=True)
    return None


async def send_command(client: BleakClient, payload: dict, want_status=True):
    import json
    data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    await client.write_gatt_char(CTRL_UUID, data, response=True)
    if not want_status:
        return None
    await asyncio.sleep(1.3)  # 等 UI 线程 1Hz 循环消费命令
    raw = await client.read_gatt_char(STATUS_UUID)
    return parse_snapshot(bytes(raw))


async def cmd_scan(args):
    await find_device(timeout=args.timeout)


async def cmd_status(args):
    addr = await find_device(args.address)
    if not addr:
        print("未找到设备"); return
    async with connected(addr) as client:
        raw = await client.read_gatt_char(STATUS_UUID)
        print_status(parse_snapshot(bytes(raw)))


def print_status(s):
    if "error" in s:
        print(f"状态解析失败: {s['error']}")
        return
    print("┌─ 设备状态 ──────────────────────")
    print(f"│ 页面      {s['page']} (id={s['page_id']})")
    print(f"│ 视图      {s['view']}")
    print(f"│ 日期      {s['date']}  日程 {s['events']} 项")
    print(f"│ 电量      {s['battery']}%")
    print(f"│ Wi-Fi     {'已连接' if s['wifi'] else '断开'}    BLE: {'开' if s['ble'] else '关'}")
    print(f"│ 数据版本  {s['schedule_version']}")
    print(f"│ 固件      {s['firmware']}")
    print(f"│ 上次命令  {s['last_status']}")
    print("└──────────────────────────────────")


async def cmd_page(args):
    addr = await find_device(args.address)
    if not addr: return
    async with connected(addr) as client:
        st = await send_command(client, {"cmd": "page", "page": args.page})
        print_status(st) if st else print("已发送")


async def cmd_key(args):
    addr = await find_device(args.address)
    if not addr: return
    async with connected(addr) as client:
        st = await send_command(client, {"cmd": "key", "key": args.key})
        print_status(st) if st else print("已发送")


async def cmd_goto(args):
    addr = await find_device(args.address)
    if not addr: return
    async with connected(addr) as client:
        st = await send_command(client, {"cmd": "goto", "date": args.date, "view": args.view})
        print_status(st) if st else print("已发送")


async def cmd_refresh(args):
    addr = await find_device(args.address)
    if not addr: return
    async with connected(addr) as client:
        st = await send_command(client, {"cmd": "refresh"})
        print_status(st) if st else print("已发送")


async def cmd_sleep(args):
    addr = await find_device(args.address)
    if not addr: return
    async with connected(addr) as client:
        await send_command(client, {"cmd": "sleep"}, want_status=False)
        print("已发送深睡命令，设备即将断连（按 BOOT 键唤醒）")


def notification_handler(sender, data):
    s = parse_snapshot(bytes(data))
    if "error" in s:
        print(f"通知解析失败: {s['error']}")
    else:
        print(f"[通知] {s['page']} {s['date']} {s['events']}项 电量{s['battery']}% 上次={s['last_status']}")


async def cmd_watch(args):
    addr = await find_device(args.address)
    if not addr: return
    async with connected(addr) as client:
        await client.start_notify(STATUS_UUID, notification_handler)
        print("已订阅状态通知，按 Ctrl+C 退出。先发一条命令试试：")
        print("  另开终端: python ble_control.py key down")
        try:
            while True:
                await asyncio.sleep(1)
        except KeyboardInterrupt:
            await client.stop_notify(STATUS_UUID)
            print("\n已取消订阅")


def build_parser():
    p = argparse.ArgumentParser(description="NOTE4C 蓝牙远程控制")
    p.add_argument("--address", help="设备 MAC 地址（跳过扫描）")
    sub = p.add_subparsers(dest="action", required=True)

    sp = sub.add_parser("scan", help="扫描设备")
    sp.add_argument("--timeout", type=float, default=8.0)
    sp.set_defaults(func=cmd_scan)

    sub.add_parser("status", help="读取状态快照").set_defaults(func=cmd_status)

    sp = sub.add_parser("page", help="切换页面")
    sp.add_argument("page", choices=["schedule", "calendar", "gallery", "settings"])
    sp.set_defaults(func=cmd_page)

    sp = sub.add_parser("key", help="模拟按键")
    sp.add_argument("key", choices=["up", "down", "boot", "boot_long"])
    sp.set_defaults(func=cmd_key)

    sp = sub.add_parser("goto", help="跳到指定日期")
    sp.add_argument("date", help="YYYY-MM-DD")
    sp.add_argument("--view", default="day", choices=["day", "month", "detail"])
    sp.set_defaults(func=cmd_goto)

    sub.add_parser("refresh", help="强制刷屏").set_defaults(func=cmd_refresh)
    sub.add_parser("sleep", help="立即深睡").set_defaults(func=cmd_sleep)
    sub.add_parser("watch", help="订阅状态通知").set_defaults(func=cmd_watch)
    return p


def main():
    args = build_parser().parse_args()
    try:
        asyncio.run(args.func(args))
    except KeyboardInterrupt:
        print("\n已中断")


if __name__ == "__main__":
    main()
