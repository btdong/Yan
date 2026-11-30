#!/usr/bin/env python3
"""
ota_push.py — 通过 Wi-Fi HTTP 给 NOTE4C 日程固件推送 OTA 更新。

设计要点（对应固件端 ota_manager）：
  * 只写备用 ota 槽，当前运行固件和 assets(日程/照片)、nvs(Wi-Fi) 分区不动
  * 上传前算 SHA256，固件 commit 时再算一遍比对，不一致直接 abort
  * 分块上传带 offset，乱序/丢包会被拒绝
  * 刷完自动等待重启并验证：新槽在跑 + 没有 rollback_detected
  * 固件端有 PENDING_VERIFY 观察窗口：新固件主循环卡死/白屏不会被确认，
    下次重启自动回滚——本工具会把回滚事实报出来

用法：
    python ota_push.py --host 192.168.1.50 build/app.bin     # 推送并重启
    python ota_push.py --host 192.168.1.50 --check           # 只看设备状态
    python ota_push.py --host 192.168.1.50 --abort           # 中止未完成的 OTA
    python ota_push.py --host 192.168.1.50 --no-reboot app.bin
    python ota_push.py --host 192.168.1.50 --chunk 8192 app.bin

依赖：仅标准库（urllib），无需 pip 安装。
"""

import argparse
import hashlib
import json
import sys
import time
import urllib.error
import urllib.request

CHUNK_DEFAULT = 16384        # 16 KB/块，兼顾速度与 httpd 稳定性
MAX_IMAGE = 0x3E0000          # 3.875 MB，与固件 kMaxImageSize 一致
REBOOT_WAIT = 40              # 设备重启 + Wi-Fi 重连最长等待秒数
POLL_INTERVAL = 2.0


def api(host, path, payload=None, timeout=30):
    """调用设备 HTTP API。payload 为 dict 时发 JSON，为 bytes 时发原始二进制。"""
    url = "http://%s%s" % (host, path)
    data = None
    headers = {}
    if isinstance(payload, dict):
        data = json.dumps(payload).encode("utf-8")
        headers["Content-Type"] = "application/json"
    elif isinstance(payload, (bytes, bytearray)):
        data = bytes(payload)
        headers["Content-Type"] = "application/octet-stream"
    req = urllib.request.Request(url, data=data, headers=headers, method="POST" if data is not None else "GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            body = resp.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as e:
        body = e.read().decode("utf-8", errors="replace")
        raise RuntimeError("HTTP %d from %s: %s" % (e.code, path, body[:200]))
    except urllib.error.URLError as e:
        raise RuntimeError("无法连接 %s: %s" % (url, e.reason))
    try:
        return json.loads(body)
    except json.JSONDecodeError:
        return {"ok": False, "raw": body[:300]}


def check(host):
    st = api(host, "/api/ota/status", timeout=8)
    running = st.get("running", "?")
    state = st.get("state", "?")
    img = st.get("img_state", "?")
    pending = st.get("pending_verify", False)
    rollback = st.get("rollback_detected", False)
    print("  运行槽      : %s" % running)
    print("  OTA 状态    : %s" % state)
    print("  镜像状态    : %s (2=PENDING_VERIFY, 1=VALID)" % img)
    print("  待确认      : %s" % ("是" if pending else "否"))
    print("  检测到回滚  : %s" % ("是 ← 上次固件启动失败被回滚！" if rollback else "否"))
    return st


def wait_online(host, timeout=REBOOT_WAIT):
    """等待设备重启后 HTTP 恢复。"""
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            st = api(host, "/api/ota/status", timeout=3)
            if st.get("ok"):
                return st
        except RuntimeError as e:
            last = e
        time.sleep(POLL_INTERVAL)
    raise RuntimeError("设备重启后 %ds 内未恢复 HTTP%s" % (timeout, "（%s）" % last if last else ""))


def push(host, image_path, chunk_size, do_reboot):
    with open(image_path, "rb") as f:
        image = f.read()
    size = len(image)
    if size == 0:
        raise RuntimeError("固件文件为空")
    if size > MAX_IMAGE:
        raise RuntimeError("固件 %d 字节超过上限 %d 字节" % (size, MAX_IMAGE))

    sha = hashlib.sha256(image).hexdigest()
    print("固件: %s" % image_path)
    print("  大小  : %d 字节 (%.2f MB)" % (size, size / 1024 / 1024))
    print("  SHA256: %s" % sha)

    print("\n[1/5] 检查设备当前状态")
    st = api(host, "/api/ota/status", timeout=8)
    print("  运行槽: %s  状态: %s" % (st.get("running", "?"), st.get("state", "?")))

    print("\n[2/5] 开始 OTA 会话")
    r = api(host, "/api/ota/begin", {"size": size, "sha256": sha})
    if not r.get("ok"):
        raise RuntimeError("begin 失败: %s" % r.get("error", r))
    target = r.get("target", "?")
    print("  目标槽: %s （当前运行槽不受影响）" % target)

    print("\n[3/5] 分块上传 (%d 字节/块)" % chunk_size)
    offset = 0
    t0 = time.time()
    try:
        while offset < size:
            block = image[offset:offset + chunk_size]
            r = api(host, "/api/ota/data?offset=%d" % offset, block, timeout=60)
            if not r.get("ok"):
                raise RuntimeError("offset=%d 上传失败: %s" % (offset, r.get("error", r)))
            offset += len(block)
            pct = offset * 100 // size
            sys.stdout.write("\r  进度: %d/%d 字节 (%d%%)" % (offset, size, pct))
            sys.stdout.flush()
    except Exception:
        print("\n  上传中断，尝试 abort…")
        try:
            api(host, "/api/ota/abort", {}, timeout=8)
        except Exception:
            pass
        raise
    print("\n  上传完成，用时 %.1fs" % (time.time() - t0))

    print("\n[4/5] 校验并提交（SHA256 不符固件会拒绝）")
    r = api(host, "/api/ota/commit", {"reboot": do_reboot}, timeout=30)
    if not r.get("ok"):
        raise RuntimeError("commit 失败: %s" % r.get("error", r))
    print("  提交成功，boot 分区已指向 %s" % target)

    if not do_reboot:
        print("\n[5/5] 未重启（--no-reboot）。新固件将在下次重启时生效。")
        return

    print("\n[5/5] 等待设备重启并验证…")
    st = wait_online(host)
    print("  新运行槽: %s" % st.get("running", "?"))
    if st.get("running") != target:
        print("  ⚠ 运行槽不是 %s，可能被回滚——固件可能白屏/启动失败" % target)
    if st.get("rollback_detected"):
        print("  ⚠⚠ 检测到回滚！新固件启动失败，已自动退回旧固件。请检查固件。")
    elif st.get("pending_verify"):
        print("  … 新固件仍在观察期（PENDING_VERIFY），确认前请勿断电")
    else:
        print("  ✓ 新固件运行且已确认，OTA 完成")
    print("\n完成。建议再手动重启一次，确认固件稳定后不再回滚。")


def main():
    ap = argparse.ArgumentParser(description="NOTE4C 固件 OTA 推送工具（Wi-Fi HTTP）")
    ap.add_argument("--host", required=True, help="设备 IP，如 192.168.1.50；AP 模式为 192.168.4.1")
    ap.add_argument("image", nargs="?", help="固件 .bin 文件路径")
    ap.add_argument("--check", action="store_true", help="只查询设备 OTA 状态")
    ap.add_argument("--abort", action="store_true", help="中止未完成的 OTA 会话")
    ap.add_argument("--no-reboot", action="store_true", help="提交但不立即重启")
    ap.add_argument("--chunk", type=int, default=CHUNK_DEFAULT, help="每块字节数（默认 %d）" % CHUNK_DEFAULT)
    args = ap.parse_args()

    try:
        if args.check:
            check(args.host)
            return
        if args.abort:
            r = api(args.host, "/api/ota/abort", {}, timeout=8)
            print("abort:", r)
            return
        if not args.image:
            ap.error("需要提供固件文件路径（或用 --check / --abort）")
        if args.chunk < 256 or args.chunk > 60000:
            ap.error("--chunk 需在 256~60000 之间")
        push(args.host, args.image, args.chunk, not args.no_reboot)
    except (RuntimeError, OSError) as e:
        print("错误: %s" % e, file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
