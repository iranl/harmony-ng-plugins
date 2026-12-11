#!/usr/bin/env python3
"""Host test for ps5-wake on-demand mode (HARMONY_ON_DEMAND=1) against a fake hub_btstack socket."""
import json
import os
import socket
import subprocess
import sys
import time

binary, work = sys.argv[1], sys.argv[2]
os.makedirs(work, exist_ok=True)
bt_path = os.path.join(work, "bt.sock")
plug_path = os.path.join(work, "ps5-wake.sock")
for p in (bt_path, plug_path):
    if os.path.exists(p):
        os.unlink(p)

bt = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
bt.bind(bt_path)
bt.settimeout(3)
log = open(os.path.join(work, "plugin.log"), "w")


def send(obj):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps(obj).encode(), plug_path)
    s.close()


failed = 0


def check(cond, name):
    global failed
    print("  %s %s" % ("PASS" if cond else "FAIL", name))
    failed += 0 if cond else 1


# 1. On-demand rest-mode wake: sends bt_page and exits 0
od_env = dict(os.environ, HARMONY_ON_DEMAND="1")
p = subprocess.Popen([binary, plug_path], env=od_env, stdout=log, stderr=subprocess.STDOUT)
try:
    for _ in range(50):
        if os.path.exists(plug_path):
            break
        time.sleep(0.05)
    send({"command": "Wake", "action": "tap", "config": {"host_mac": "AA:BB:CC:DD:EE:FF"}})
    try:
        cmd = bt.recv(256).decode()
    except socket.timeout:
        cmd = ""
    check(cmd == "bt_page AA:BB:CC:DD:EE:FF\n", "on-demand rest-mode wake sends bt_page")
    check(p.wait(timeout=3) == 0, "on-demand ps5-wake exits 0 after command")
finally:
    if p.poll() is None:
        p.terminate()
        p.wait(5)

# 2. Persistent fallback (HARMONY_ON_DEMAND unset): stays running after command
p2 = subprocess.Popen([binary, plug_path], stdout=log, stderr=subprocess.STDOUT)
try:
    for _ in range(50):
        if os.path.exists(plug_path):
            break
        time.sleep(0.05)
    send({"command": "Wake", "action": "tap", "config": {"host_mac": "11:22:33:44:55:66"}})
    try:
        cmd2 = bt.recv(256).decode()
    except socket.timeout:
        cmd2 = ""
    time.sleep(0.2)
    check(cmd2 == "bt_page 11:22:33:44:55:66\n" and p2.poll() is None,
          "persistent fallback stays running without HARMONY_ON_DEMAND")
finally:
    if p2.poll() is None:
        p2.terminate()
        p2.wait(5)

bt.close()
log.close()
sys.exit(1 if failed else 0)
