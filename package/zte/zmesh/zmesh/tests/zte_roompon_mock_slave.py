#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
End-to-end test of RoomPON in zmeshd (zte_oem module) against a mock stock
G1615 slave. ubus() below sends an op through zmesh.mod.call and returns its
status, which is numbered as the ubus status codes.

The mock speaks what the G1615 /bin/fttr (V3.0.6P2N3) sends, taken from the
binary (not from roompon.c): report_roompon_slave_cap 0x14ca0 (zlib, plain
names, only handled M->S ids), report BR0 0x1bad8, STA info 0x1bf80,
notify_roompon_slave_event_buf 0x1885c (MAC + BE event + body), and it
checks what the master sends against the AV5 master layouts.

The ZSCP part (event 17 requests, event 16 answers) follows the G1615
V3.0.6P3N4 /bin/fttr: zscp_slave_recv_cmd_req sub_29D60 (answer shells,
0x00 + zlib when the text is 16256 bytes or more), op handlers
0x2b7d4/0x2a528/0x33ee8/0x34888 (field names), sub_18BC8 (answer on a new
session to the master's 23003, no trailing sequence). ZSCP alarms (event
12) as zscp_notify_slave_event prints them, perf data (event 44) as
zxscp_gpb_Pd_Msg_Proc frames it (MAC + BE32 field + protobuf).

Usage (native Linux, in a network namespace of its own: the slaves use
127.0.0.2..7 and the fixed ports 23002, 23003 and 23080):
  unshare -rn sh -c 'ip link set lo up; zte_roompon_mock_slave.py <bindir> [<workdir>]'
bindir holds zmeshd (built with ZMESH_ZTE_ROOMPON=1, zte_oem builtin),
zmesh-ctl and, optionally, zte_roompon_fail_bind.so. RP_MODE=mgmt (default)
runs zmeshd --mgmt-only, RP_MODE=controller as the mesh controller.
RP_MODDIR: module dir (a zmeshd without zte_oem builtin loads
mod_zte_oem.so from there). All MAC/SN/key values here are fake.
"""
import json, os, socket, struct, subprocess, sys, threading, time, zlib

QROOT = sys.argv[1]
WORK = sys.argv[2] if len(sys.argv) > 2 else "/tmp/rp-mock"
SOCK = os.path.join(WORK, "zmesh.sock")
MODE = os.environ.get("RP_MODE", "mgmt")
MASTER = ("127.0.0.1", 23003)
SLAVE_IP = "127.0.0.2"
SLAVE_MAC = "0011223344AA"          # fake
SLAVE_MAC17 = "00:11:22:33:44:aa"
# Z1 (fake) lists no MF: everything goes over ZSCP. Z2 lists MF but its
# mf_mqtt answers with an error Status, so calls fall back to ZSCP.
Z1_IP, Z1_MAC, Z1_MAC17 = "127.0.0.4", "0011223344BB", "00:11:22:33:44:bb"
Z2_IP, Z2_MAC, Z2_MAC17 = "127.0.0.5", "0011223344CC", "00:11:22:33:44:cc"
# Z3 (fake): its 23002 stops accepting for a while, so frames queue up.
Z3_IP, Z3_MAC, Z3_MAC17 = "127.0.0.6", "0011223344DD", "00:11:22:33:44:dd"
# Z4 (fake): MF slave for the forced upgrade test.
Z4_IP, Z4_MAC, Z4_MAC17 = "127.0.0.7", "0011223344EE", "00:11:22:33:44:ee"
# Z5 (fake): MF slave for the reboot test.
Z5_IP, Z5_MAC, Z5_MAC17 = "127.0.0.8", "0011223344FF", "00:11:22:33:44:ff"
FAKE_PSK = "mockpsk-secret1"
FAKE_VRDAT = "fake-vrdat-kept"

NAMES = {
    0: "ID_FTTR_CUSTOMIZE_START", 1: "ID_FTTR_REPORT_SLAVE_BR0_ADDRESS",
    2: "ID_FTTR_REPORT_SLAVE_STA_INFO", 3: "ID_FTTR_IPTVBIND_MASTER_TO_SLAVE",
    4: "ID_FTTR_WEBLOGINUSERPASS_MASTER_TO_SLAVE", 5: "ID_FTTR_WANLEDSTATUS_MASTER_TO_SLAVE",
    6: "ID_FTTR_SLAVE_BR0_UP_SLAVE_TO_MASTER", 7: "ID_FTTR_IPTV_BIND_SET_MASTER_TO_SLAVE",
    8: "ID_FTTR_SLAVE_OPTICAL_MASTER_TO_SLAVE", 9: "ID_FTTR_WLAN_RADIO_SET_MASTER_TO_SLAVE",
    10: "ID_FTTR_WLAN_RADIO_GET_MASTER_TO_SLAVE", 11: "ID_FTTR_WEB_MASTER_SYNCHRONIZE_SLAVE",
    12: "ID_FTTR_ZSCP_ALARM_SLAVE_TO_MASTER", 13: "ID_FTTR_SEND_ROOMPON_MASTEROUI_ANDSN",
    14: "ID_FTTR_SEND_LINKINFO_MASTER_TO_SLAVE", 15: "ID_FTTR_REPORT_STA_INFO_SLAVE_TO_MASTER",
    16: "ID_FTTR_ZSCP_OPERESP_S_TO_M", 17: "ID_FTTR_ZSCP_OPEREQ_M_TO_S",
    18: "ID_FTTR_WLAN_SET_MASTER_TO_SLAVE", 19: "ID_FTTR_PORT_VLAN_SET_M_TO_S",
    20: "ID_FTTR_PORT_VLAN_REPORT_S_TO_M", 21: "ID_FTTR_DHCP_FILTER_SET_MASTER_TO_SLAVE",
    22: "ID_FTTR_SLAVE_BOSA_MASTER_TO_SLAVE", 23: "ID_FTTR_PORT_ISOLATE_MASTER_TO_SLAVE",
    30: "ID_FTTR_MF_ALARM_S_TO_M", 31: "ID_FTTR_MF_CMDREQ_M_TO_S",
    32: "ID_FTTR_MF_CMDRESP_S_TO_M", 33: "ID_FTTR_MF_REPORT_S_TO_M",
    34: "ID_FTTR_REPORT_SLAVE_CAP", 35: "ID_FTTR_MF_PERF_DATA_SLAVE_AND_MASTER",
    36: "ID_FTTR_SLAVE_TSERVER_MASTER_TO_SLAVE",
    44: "ID_FTTR_ZSCP_PERF_DATA_SLAVE_AND_MASTER",
    45: "ID_FTTR_PON_DISTANCE_SET_MASTER_TO_SLAVE",
}
# G1615 slave binary handler table 0x69ee4 (the ids it lists for <= 37).
SLAVE_HANDLED = [11, 4, 5, 8, 22, 10, 9, 13, 7, 14, 18, 21, 31, 17, 35, 36]
NO_MF = [i for i in SLAVE_HANDLED if i != 31]
SLAVE_BINARY = list(range(1, 24)) + list(range(30, 36))
MASTER_CAP = list(range(0, 24)) + list(range(30, 37)) + [46]   # 44 only by list master_cap

LED_ON = b"\x01\0\0\0"     # event 5 body: LE u32 1 (G1615 HandleLedStatusUpdate)

fails = 0
procs = []
SERVERS = []        # every SlaveServer, for the restart and final event 5 checks
FAIL_BIND = None    # flag file of tests/fail_bind.c, None when not preloaded


def check(cond, what):
    global fails
    if cond:
        print("ok   ", what)
    else:
        fails += 1
        print("FAIL ", what)


def frame(t, payload):
    return struct.pack(">I", len(payload) + 1) + bytes([t]) + payload


def recv_exact(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise EOFError
        b += c
    return b


def recv_frame(s):
    ln = struct.unpack(">I", recv_exact(s, 4))[0]
    body = recv_exact(s, ln)
    return body[0], body[1:]


def connect_master(ip=SLAVE_IP):
    s = socket.socket()
    s.bind((ip, 0))
    s.settimeout(5)
    s.connect(MASTER)
    return s


def post_json(obj, compress=False, ip=SLAVE_IP):
    """One session as the G1615 does it: connect, post, read answer, close."""
    s = connect_master(ip)
    js = json.dumps(obj).encode()
    if compress == "stock":
        # Stock PA_JSON_Sender_to_PlugC(compress=1): type 1 + 0x00 + zlib + NUL pad to len(js)+5
        z = zlib.compress(js + b"\0", 9)
        pkt = frame(1, b"\0" + z)
        if len(pkt) < len(js) + 5:
            pkt += b"\0" * (len(js) + 5 - len(pkt))
        s.sendall(pkt)
    elif compress:
        s.sendall(frame(0, zlib.compress(js + b"\0", 9)))
    else:
        s.sendall(frame(1, js))
    t, p = recv_frame(s)
    s.close()
    return t, json.loads(p.decode())


def send_event(ev, body, ip=SLAVE_IP, mac=SLAVE_MAC):
    s = connect_master(ip)
    s.sendall(frame(2, bytes.fromhex(mac) + struct.pack(">I", ev) + body))
    s.close()


def cjson_print(obj):
    """cJSON_Print layout (tabs, newlines), as the G1615 sends ZSCP answers."""
    return json.dumps(obj, indent="\t", separators=(",", ":\t")).encode()


def zscp_body(obj):
    """sub_29D60: 0x00 + compress2(9) of the text when it is >= 16256 bytes."""
    txt = cjson_print(obj)
    if len(txt) >= 16256:
        return b"\0" + zlib.compress(txt, 9)
    return txt


ZSCP_OPS = ("GET_FSU_INFO", "GET_EX_STA_INFO", "GET_FSU_WLAN_SSID_INFO",
            "GET_FSU_WLAN_RADIO_INFO", "SET_FSU_WLAN_SSID_INFO", "SET_FSU_WLAN_RADIO_INFO",
            "GET_FSU_LAN_INFO", "GET_FSU_UPPON_INFO", "GET_WIFI_NEIGHBOR")


class ZscpSlave:
    """Answers event 17 like the G1615 fttr op table off_6AE58 (fake data)."""

    def __init__(self, ip, mac):
        self.ip, self.mac = ip, mac
        self.fail_next = False
        self.n_sta = 3

    def answer(self, req):
        P = req.get("parameter") if isinstance(req.get("parameter"), dict) else {}
        cmd, seq, rid = P.get("CmdType") or "", P.get("SequenceId", ""), req.get("id")
        res = {"Status": "0", "CmdType": cmd}
        # WLAN ops need a top-level string id, else the generic failure shape
        needs_id = cmd.startswith(("GET_FSU_WLAN", "SET_FSU_WLAN"))
        bad = self.fail_next or (needs_id and not isinstance(rid, str)) or \
            not all(isinstance(v, str) for v in P.values())
        self.fail_next = False
        if bad or cmd not in ZSCP_OPS:
            res = {"Status": "-1", "CmdType": cmd}
        elif cmd == "GET_FSU_INFO":
            res["FSUList"] = {"Num": "1" if P.get("MAC") == self.mac else "0",
                              "DeviceType": "G1615", "Manufacturer": "ZTE",
                              "SerialNumber": "ZTEGFAKE0002", "MAC": self.mac,
                              "SoftwareVersion": "V3.0.6P3N4", "DeviceStatus": "ONLINE",
                              "UpTime": "1234", "UplinkType": "Fiber",
                              "CpuPercent": "9", "MemPercent": "41"}
        elif cmd == "GET_EX_STA_INFO":
            res["SingleSta"] = "true" if P.get("MAC") else "false"
            res["List"] = [{"MAC": "A1A2A3A4%04X" % i, "UpLinkMaxNegotiationRate": "866",
                            "DownLinkMaxNegotiationRate": "866", "UpLinkNegotiationRate": "433",
                            "DownLinkNegotiationRate": "650", "AntennaNum": "2",
                            "CurrentChannelWidth": "80", "PowerLevel": "-55",
                            "WifiStandard": "ac"} for i in range(self.n_sta)]
        elif cmd == "GET_FSU_WLAN_SSID_INFO":
            res["FSUList"] = {"MAC": self.mac, "List": [
                {"SSIDIndex": str(i), "SSID": "mock-%d" % i, "ENCRYPT": "3",
                 "Enable": "1" if i in (1, 5) else "0",
                 "RadioType": "2.4G" if i <= 4 else "5G", "PWD": FAKE_PSK}
                for i in range(1, 9)],
                "HardwareSwitch2.4G": "true", "HardwareSwitch5G": "true"}
        elif cmd == "GET_FSU_WLAN_RADIO_INFO":
            if P.get("RadioType") not in ("ALL", "2.4G", "5G"):
                res = {"Status": "-1", "CmdType": cmd}
            else:
                res["FSUList"] = {"MAC": self.mac, "radioinfo": [
                    {"RadioType": "2.4G", "Enable": "1", "Channel": "6"},
                    {"RadioType": "5G", "Enable": "1", "Channel": "36"}]}
        # Placeholders below: the answer layouts of GET_WIFI_NEIGHBOR,
        # GET_FSU_LAN_INFO and GET_FSU_UPPON_INFO were not taken from the
        # binary; only the request side and the Status shell are tested.
        elif cmd == "GET_WIFI_NEIGHBOR":
            if P.get("RadioType") not in ("2.4G", "5G"):
                res = {"Status": "-1", "CmdType": cmd}
            else:
                res["NeighborList"] = [{"SSID": "near", "Channel": "6", "RSSI": "-70"}]
        elif cmd == "GET_FSU_LAN_INFO":
            res["LanList"] = [{"PortIndex": "1", "Status": "Up", "Rate": "1000"}]
        elif cmd == "GET_FSU_UPPON_INFO":
            res["RxPower"] = "-18.5"
        res["SequenceId"] = seq
        out = {"errCode": "0", "result": res}
        if rid is not None:
            out["id"] = rid
        return zscp_body(out)


class SlaveServer(threading.Thread):
    """Listens on <slave>:23002 like G1615 lmCreateSocketListen.

    mf: None (no answer to event 31) or a function(Parameter) -> event 32
    body (dict) or None. perf: answer event 44 requests.
    """

    def __init__(self, ip=SLAVE_IP, zscp=None, mac=SLAVE_MAC, mf=None, perf=False,
                 backlog=8):
        super().__init__(daemon=True)
        self.events = []
        self.ip, self.mac = ip, mac
        self.zscp, self.mf, self.perf = zscp, mf, perf
        self.lock = threading.Condition()
        self.running = threading.Event()
        self.running.set()
        self.ls = socket.socket()
        self.ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ls.bind((ip, 23002))
        self.ls.listen(backlog)
        SERVERS.append(self)

    def run(self):
        while True:
            self.running.wait()
            try:
                c, _ = self.ls.accept()
            except OSError:
                return      # listening socket shut down by the test
            c.settimeout(5)
            try:
                t, p = recv_frame(c)
            except Exception:
                c.close()
                continue
            c.close()
            ev = struct.unpack(">I", p[:4])[0]
            seq = struct.unpack(">H", p[-2:])[0]
            body = p[4:-2]
            with self.lock:
                self.events.append((t, ev, body, seq))
                self.lock.notify_all()
            try:
                if ev == 17 and self.zscp:
                    # Nothing back on 23002 (sub_1CCA0); answer on a new session.
                    send_event(16, self.zscp.answer(json.loads(body.decode())),
                               self.ip, self.mac)
                elif ev == 31 and self.mf:
                    r = self.mf(json.loads(body.decode()).get("Parameter", {}))
                    if r is not None:
                        send_event(32, json.dumps(r).encode(), self.ip, self.mac)
                elif ev == 44 and self.perf and len(body) == 4:
                    # MAC + BE32 field + packed protobuf-c (fake bytes)
                    send_event(44, bytes.fromhex(self.mac) + body + b"\x0a\x03abc",
                               self.ip, self.mac)
            except Exception as e:
                print("mock answer failed:", e)

    def wait(self, n, tmo=8):
        end = time.time() + tmo
        with self.lock:
            while len(self.events) < n and time.time() < end:
                self.lock.wait(0.2)
            return list(self.events)

    def wait_ev(self, ev, n0, tmo=8):
        """Wait for an event ev after index n0; returns its body or None."""
        end = time.time() + tmo
        with self.lock:
            while time.time() < end:
                for e in self.events[n0:]:
                    if e[1] == ev:
                        return e[2]
                self.lock.wait(0.2)
        return None


def mf_error(P):
    """mf_mqtt answering every command with Status -3 (missing parameters)."""
    return {"Result": "0", "return_Parameter": {"Status": "-3", "CmdType": P.get("CmdType"),
                                                "SequenceId": P.get("SequenceId")}}


def ipc(req, tmo=10):
    """One zmeshd IPC request (a JSON line), the answer text."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(tmo)
    s.connect(SOCK)
    s.sendall((json.dumps(req) + "\n").encode())
    b = b""
    while True:
        c = s.recv(65536)
        if not c:
            break
        b += c
    s.close()
    return b.decode()


def mod_call(params):
    """zmesh.mod.call to zte_oem: (result object, raw answer text)."""
    raw = ipc({"jsonrpc": "2.0", "id": 1, "method": "zmesh.mod.call",
               "module": "zte_oem", "params": params})
    return json.loads(raw).get("result") or {}, raw


def result_of(res, raw):
    """status, data and the raw text of an answer (inline or in a file)."""
    if "file" in res:
        txt = open(res["file"]).read()
        return res.get("status", 9), json.loads(txt), txt
    return res.get("status", 9), res.get("data"), raw


def ubus_raw_call(method, args=None, tmo=30):
    """One zmesh.mod.call op: waits on the ticket, rc = status."""
    p = {"op": method}
    p.update(args or {})
    try:
        res, raw = mod_call(p)
    except (OSError, ValueError) as e:
        return 9, None, str(e), ""
    if "ticket" in res:
        tk = res["ticket"]
        end = time.time() + tmo
        while time.time() < end:
            time.sleep(0.05)
            res, raw = mod_call({"op": "result", "ticket": tk})
            if not res.get("pending"):
                break
        else:
            return 7, None, "timeout", ""      # UBUS_STATUS_TIMEOUT
    rc, data, txt = result_of(res, raw)
    return rc, data, res.get("error", ""), txt


def ubus(method, args=None, tmo=30):
    rc, data, err, _ = ubus_raw_call(method, args, tmo)
    return rc, data, err


def ubus_raw(method, args=None, tmo=30):
    """the answer text as sent (duplicate keys visible)."""
    return ubus_raw_call(method, args, tmo)[3]


def ubus_async(method, args, result):
    result["r"] = ubus(method, args)


def call(srv, method, mac17, args=None, n=1):
    """ubus call in a thread; returns (rc, out, the first n events it sent)."""
    n0 = len(srv.events)
    res = {}
    a = {"mac": mac17}
    a.update(args or {})
    th = threading.Thread(target=ubus_async, args=(method, a, res))
    th.start()
    srv.wait(n0 + n, 25)
    th.join(40)
    rc, out, _ = res.get("r", (1, None, ""))
    return rc, out or {}, srv.events[n0:n0 + n]


def jbody(ev):
    return json.loads(ev[2].decode()) if ev else {}


def slave_entry(mac17):
    rc, lst, _ = ubus("list")
    for e in (lst or {}).get("slaves", []):
        if e["mac"] == mac17:
            return e
    return {}


def cap_msg(mac17, caps):
    return {"rpcMethod": "Post", "parameter": {
        "CmdType": "ROOMPON_SLAVE_REPORT_CAP", "MAC": mac17,
        "SlaveApiCapInStr": [NAMES[i] for i in sorted(caps)],
        "BinaryCmptlist": [NAMES[i] for i in SLAVE_BINARY]}}


def br0_msg(ip, mac):
    return {"rpcMethod": "Post", "parameter": {
        "CmdType": "ROOMPON_SLAVE_REPORT_BR0_ADDRESS", "SN": "ZTEGFAKE" + mac[-4:],
        "BR0_Address": ip, "MAC": mac, "DeviceType": "G1615", "Manufacturer": "ZTE",
        "SoftwareVersion": "V3.0.6P2T2", "InrSoftwareVersion": "V3.0.6P3N4",
        "zscpApiCap": "50 74 98 116", "CpeRegionCode": "410", "VrDat": FAKE_VRDAT}}


def register(ip, mac, mac17, caps):
    post_json(cap_msg(mac17, caps), compress="stock", ip=ip)
    post_json(br0_msg(ip, mac), ip=ip)


def write_conf(conf, opts):
    """roompon-conf.json as zmeshd.init writes it from zmesh.roompon."""
    tmp = conf + ".tmp"
    with open(tmp, "w") as f:
        json.dump(opts, f)
    os.chmod(tmp, 0o600)
    os.rename(tmp, conf)


def apply_uci(opts, text):
    """'option k v' replaces, 'list k v' appends (as uci reads them)."""
    for ln in text.splitlines():
        w = ln.split(None, 2)
        if len(w) == 3 and w[0] in ("option", "list"):
            v = w[2].strip().strip("'")
            if w[0] == "option":
                opts[w[1]] = v
            else:
                opts.setdefault(w[1], []).append(v)


def main():
    os.makedirs(WORK, exist_ok=True)
    conf = os.path.join(WORK, "roompon-conf.json")
    opts = {"enabled": "1", "require_fttr": "1"}
    apply_uci(opts, """
	option listen_device 'lo'
	option debug '2'
	option poll_interval '0'
	option mesh_enable '1'
	option oui 'AABBCC'
	option sn 'ZWRTTEST0001'
	option mf_timeout '5'
	option zscp_timeout '8'
	option out_read_ms '300'
	option upgrade_port '23080'
""")
    write_conf(conf, opts)
    zconf = os.path.join(WORK, "zmeshd.json")
    with open(zconf, "w") as f:
        # zmeshd gates on WSC enrolment by default; the slaves here are on
        # lo, not on a trusted bridge port, so turn the gate off
        json.dump({"fttr_master": True, "bridge": "lo", "role": "controller",
                   "ssid": "mock-mesh", "passphrase": "mock-mesh-psk1",
                   "wps_gate_1905": False}, f)
    for d in ("mods", "profiles", "hooks"):
        os.makedirs(os.path.join(WORK, d), exist_ok=True)
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    state = os.path.join(WORK, "roompon.json")
    if os.path.exists(state):
        os.unlink(state)
    log = open(os.path.join(WORK, "zmeshd.log"), "w")
    # tests/zte_roompon_fail_bind.so makes bind() to the upgrade port fail
    # while FAIL_BIND exists, SO_BINDTODEVICE of a listener while
    # FAIL_BIND.dev does (forced upgrade test).
    global FAIL_BIND
    denv = dict(os.environ)
    denv["ZMESH_LOG_STDERR"] = "1"
    denv["ZMESH_STATE_DIR"] = WORK
    shim = os.path.join(QROOT, "zte_roompon_fail_bind.so")
    if os.path.exists(shim):
        FAIL_BIND = os.path.join(WORK, "fail_bind")
        for flag in (FAIL_BIND, FAIL_BIND + ".dev"):
            if os.path.exists(flag):
                os.unlink(flag)
        denv.update(LD_PRELOAD=shim, RP_FAIL_BIND=FAIL_BIND, RP_FAIL_BIND_PORT="23080")

    def start_daemon():
        args = [os.path.join(QROOT, "zmeshd"), "--config", zconf, "--sock", SOCK,
                "--mod-dir", os.environ.get("RP_MODDIR") or os.path.join(WORK, "mods"),
                "--profile-dir", os.path.join(WORK, "profiles"),
                "--hook-dir", os.path.join(WORK, "hooks")]
        if MODE == "mgmt":
            args.append("--mgmt-only")
        procs.append(subprocess.Popen(args, stderr=log, stdout=log, env=denv))
        # zmeshd (ASan) takes a while to come up: wait for the listener,
        # then for the start-up WAN LED timer (1 s), as the 1.5 s did
        end = time.time() + 20
        while time.time() < end:
            time.sleep(0.1)
            if os.path.exists(SOCK):
                rc, st, _ = ubus("status", tmo=2)
                if rc == 0 and st and st.get("listening"):
                    break
        time.sleep(1.5)
    start_daemon()

    def restart_with(extra):
        d = procs.pop()
        d.terminate()
        d.wait(5)
        apply_uci(opts, extra)
        write_conf(conf, opts)
        n = {id(sv): len(sv.events) for sv in SERVERS}
        start_daemon()
        # The WAN LED on goes to every restored slave once at start: let it
        # land before the next test counts events.
        rc, lst, _ = ubus("list")
        macs = {e["mac"].replace(":", "").upper() for e in (lst or {}).get("slaves", [])
                if e.get("registered")}
        for sv in SERVERS:
            if sv.mac in macs:
                sv.wait_ev(5, n[id(sv)])
        time.sleep(0.3)

    # The main slave answers the MF commands put in mf_answers; ZSCP answers all.
    mf_answers = {}

    def mf_main(P):
        f = mf_answers.pop(P.get("CmdType"), None)
        return f(P) if f else None

    zm = ZscpSlave(SLAVE_IP, SLAVE_MAC)
    srv = SlaveServer(zscp=zm, mf=mf_main, perf=True)
    srv.start()

    rc, st, _ = ubus("status")
    check(rc == 0 and st and st["listening"] and st["port"] == 23003, "status, listening")
    check(st and "wan_state" not in st and "wan_interface" not in st and
          st.get("push_wanled") is True and st.get("force_channel") == "off",
          "status: no WAN state (not probed), push_wanled on, force_channel off")

    # 1. REPORT_CAP, stock compressed JSON (type 1 + 0x00 + zlib + trailing NUL pad)
    #    with colon-lowercase MAC as live CMCC G1615 V3.0.6P2T2 sends it.
    cap = cap_msg(SLAVE_MAC17, SLAVE_HANDLED + [44])
    cap["parameter"]["SlaveApiCapInStr"].append("ID_ZSCP_GET_FSU_INFO")
    t, r = post_json(cap, compress="stock")
    # Also verify legacy type 0 + zlib framing stays accepted.
    t0, r0 = post_json(cap, compress=True)
    check(t0 == 1 and r0.get("rpcMethod") == "Response", "legacy type 0 zlib CAP accepted")
    p = r.get("parameter", {})
    mc = p.get("MasterCapInStr", [])
    check(t == 1 and r.get("rpcMethod") == "Response" and p.get("Status") == "0",
          "CAP answer: type 1, rpcMethod Response, Status 0 (AV5 0x142bc)")
    check("31/ID_FTTR_MF_CMDREQ_M_TO_S" in mc and "32/ID_FTTR_MF_CMDRESP_S_TO_M" in mc
          and "5/ID_FTTR_WANLEDSTATUS_MASTER_TO_SLAVE" in mc
          and "44/ID_FTTR_ZSCP_PERF_DATA_SLAVE_AND_MASTER" not in mc
          and "46/ID_FTTR_CUSTOMIZE_END" in mc,
          "MasterCapInStr has '%d/%s' entries for 5, 31, 32, 46, not 44 (perf off by default)")
    check(all("/" in x for x in mc) and len(mc) == len(MASTER_CAP),
          "MasterCapInStr: %d entries 0-23, 30-36, 46" % len(mc))
    check(p.get("BinaryCmptlist") == [NAMES[i] for i in SLAVE_BINARY + [44, 45]],
          "BinaryCmptlist = G1615 own list + 44, 45 (AV5 names)")

    # 2. BR0 address (JSON type 1)
    br0 = {"rpcMethod": "Post", "parameter": {
        "CmdType": "ROOMPON_SLAVE_REPORT_BR0_ADDRESS", "SN": "ZTEGFAKE0001",
        "BR0_Address": SLAVE_IP, "MAC": SLAVE_MAC, "DhcpName": "G1615",
        "DeviceType": "G1615", "Manufacturer": "ZTE", "ManufacturerOUI": "FAKEOU",
        "HardwareVersion": "V1.0", "SoftwareVersion": "V3.0.6P2N3", "UpLinkType": "PON",
        "SupportedUniPorts": "GE:1;FE:0", "SlaveApiCap": "37 26 50 73",
        "VrDat": FAKE_VRDAT, "zscpApiCap": "", "LanPort": "1"}}
    t, r = post_json(br0)
    check(t == 1 and r == {"parameter": {"CmdType": "ROOMPON_SLAVE_REPORT_BR0_ADDRESS",
                                         "Status": "0"}},
          "BR0 answer exactly as AV5 0x21dc0 (parameter, no rpcMethod)")

    # 3. registration pushes on 23002: 11, 5 (WAN LED on, no WAN probing), 13, 14
    evs = srv.wait(4)
    time.sleep(0.5)
    ids = [e[1] for e in srv.events]
    check(ids == [11, 5, 13, 14],
          "registration pushes 11,5,13,14 (AV5 0x15d44 table order): %s" % ids)
    if len(evs) >= 4:
        by = {e[1]: e for e in evs[:4]}
        check(by[5][2] == LED_ON, "event 5 on registration: LED on 01000000: %s" % by[5][2].hex())
        m = by[11][2]
        check(all(e[0] == 2 for e in evs[:4]), "pushes are type 2 frames")
        check(len(m) == 672 and m[2] == 1 and m[28:42] == b"OBJ_MESHCFG_ID" and m[124] == 1,
              "event 11: 672 B, flag@2, OBJ_MESHCFG_ID@28, enable@124=1 (AV5 0x22b94, G1615 0x205e4)")
        o = by[13][2]
        check(len(o) == 74 and o[:9].rstrip(b"\0") == b"AABBCC" and
              o[9:].rstrip(b"\0") == b"ZWRTTEST0001", "event 13: OUI[9]+SN[65] (AV5 0x21cec)")
        check(by[14][2] == b"1;" + b"\0" * 30, "event 14: '1;' in 32 B (AV5 0x1c658)")
        seqs = [e[3] for e in evs[:4]]
        check(seqs == sorted(seqs) and seqs[0] >= 1, "u16 BE sequence increases: %s" % seqs)

    # 4. STA info
    sta = {"rpcMethod": "Post", "parameter": {
        "CmdType": "ROOMPON_SLAVE_REPORT_STA_INFO", "MAC": "a1a2a3a4a5a6",
        "Ifoffline": "false", "ParentMac": SLAVE_MAC.lower(), "Isslavesubdev": "true",
        "Interface": "wlan0", "PowerLevel": "-55", "upLinkNegotiationRate": "866",
        "downLinkNegotiationRate": "866"}}
    t, r = post_json(sta)
    check(r == {"Status": "0"}, "STA answer {'Status':'0'} (AV5 0x1a1c0)")

    rc, lst, _ = ubus("list")
    sl = (lst or {}).get("slaves", [])
    check(rc == 0 and len(sl) == 1 and sl[0]["mac"] == SLAVE_MAC17 and sl[0]["registered"]
          and sl[0]["online"] and sl[0]["clients"] == 1 and sl[0].get("SN") == "ZTEGFAKE0001"
          and sl[0].get("mf") and sl[0].get("zscp"), "list shows the slave")
    sta2 = json.loads(json.dumps(sta))
    sta2["parameter"]["MAC"] = "b1b2b3b4b5b6"
    sta2["parameter"]["ParentMac"] = ""
    post_json(sta2)
    rc, lst, _ = ubus("list")
    sl = (lst or {}).get("slaves", [])
    check(rc == 0 and sl and sl[0]["clients"] == 2, "STA without ParentMac matched by peer address")
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    check(rc == 0 and info["report"].get("VrDat") == FAKE_VRDAT,
          "BR0 report kept as received (VrDat in info)")

    # 5. MF GET_SFU_INFO: event 31, answer in event 32 with result.FSUList
    mf_answers["GET_SFU_INFO"] = lambda P: {"errCode": "0", "result": {
        "Status": "0", "CmdType": "GET_SFU_INFO", "SequenceId": P.get("SequenceId"),
        "FSUList": [{"DeviceType": "G1615", "SoftwareVersion": "V3.0.6P2N3",
                     "CpuPercent": "7", "MemPercent": "40", "WiFiBandsCapability": "2"}]}}
    rc, out, evs = call(srv, "sfu_info", SLAVE_MAC17)
    mf = evs[0] if evs else None
    check(mf is not None and mf[1] == 31, "MF request is event 31")
    if mf:
        P = jbody(mf).get("Parameter", {})
        check(P.get("CmdType") == "GET_SFU_INFO" and P.get("MAC") == SLAVE_MAC and
              P.get("SequenceId", "").isdigit() and not mf[2].endswith(b"\0"),
              "event 31 body: {'Parameter':{CmdType,SequenceId,MAC}} without NUL")
    check(rc == 0 and out.get("ok") and out.get("via") == "mf" and
          out["response"]["result"]["FSUList"][0]["CpuPercent"] == "7",
          "sfu_info answered over MF, via mf")
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    check(info.get("sfu_info", {}).get("CpuPercent") == "7", "info.sfu_info = MF FSUList[0]")

    # 6. MF timeout: the same call goes on over ZSCP (GET_STA_INFO -> GET_EX_STA_INFO)
    rc, out, evs = call(srv, "clients", SLAVE_MAC17, n=2)
    check([e[1] for e in evs] == [31, 17] and
          jbody(evs[1]).get("parameter", {}).get("CmdType") == "GET_EX_STA_INFO",
          "clients: MF event 31, then ZSCP GET_EX_STA_INFO")
    check(rc == 0 and out.get("ok") and out.get("via") == "zscp" and
          out.get("mf", {}).get("error") == "timeout" and out.get("cmd") == "GET_EX_STA_INFO",
          "MF timeout falls back to ZSCP, reply via zscp with the MF attempt: rc %s %s" %
          (rc, json.dumps(out)[:300]))
    check("mf_partial" not in out and "mf_partial_list" not in out,
          "MF timeout: no mf_partial")

    # 7. MF error Status: fallback, and the GET_STA_INFO partial list kept under "mf"
    mf_answers["GET_STA_INFO"] = lambda P: {"Result": "0", "return_Parameter": {
        "Status": "-1", "CmdType": "GET_STA_INFO", "SequenceId": P.get("SequenceId"),
        "STAInfoList": [{"MAC": "A1A2A3A4A5A6"}]}}
    rc, out, evs = call(srv, "clients", SLAVE_MAC17, n=2)
    mfr = out.get("mf", {})
    check(rc == 0 and out.get("via") == "zscp" and out.get("ok") and mfr.get("status") == -1 and
          mfr.get("response", {}).get("return_Parameter", {}).get("STAInfoList"),
          "MF Status -1 falls back; MF partial list in reply.mf")
    check(out.get("mf_partial") is True and
          out.get("mf_partial_list") == [{"MAC": "A1A2A3A4A5A6"}] and "partial" not in out,
          "MF partial + ZSCP: mf_partial true and mf_partial_list in the reply: %s" %
          {k: out.get(k) for k in ("mf_partial", "mf_partial_list", "partial")})
    # 7b. MF partial and the ZSCP fallback fails too: still flagged, list kept
    mf_answers["GET_STA_INFO"] = lambda P: {"Result": "0", "return_Parameter": {
        "Status": "-1", "CmdType": "GET_STA_INFO", "SequenceId": P.get("SequenceId"),
        "STAInfoList": [{"MAC": "A1A2A3A4A5A6"}, {"MAC": "A1A2A3A4A5A7"}]}}
    zm.fail_next = True
    rc, out, evs = call(srv, "clients", SLAVE_MAC17, n=2)
    check([e[1] for e in evs] == [31, 17] and not out.get("ok") and out.get("via") == "zscp" and
          out.get("mf_partial") is True and len(out.get("mf_partial_list") or []) == 2,
          "MF partial, ZSCP fails: ok false, mf_partial and the MF list kept: %s" %
          {k: out.get(k) for k in ("ok", "via", "mf_partial", "mf_partial_list")})
    # 7c. MF error without a list: fallback, no mf_partial
    mf_answers["GET_STA_INFO"] = mf_error
    rc, out, evs = call(srv, "clients", SLAVE_MAC17, n=2)
    check(rc == 0 and out.get("ok") and out.get("via") == "zscp" and "mf_partial" not in out,
          "MF Status -3 without a list: ZSCP answers, no mf_partial")
    # 7d. A complete list replaces the stations known from STA_INFO
    mf_answers["GET_STA_INFO"] = lambda P: {"Result": "0", "return_Parameter": {
        "Status": "0", "CmdType": "GET_STA_INFO", "SequenceId": P.get("SequenceId"),
        "STAInfoList": [{"MAC": "a1a2a3a4a5%02x" % i, "ConnectInterface": "SSID5",
                         "PowerLevel": "-40", "RadioType": "5G"} for i in range(0xb0, 0xb3)]}}
    rc, out, evs = call(srv, "clients", SLAVE_MAC17)
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    sta = info.get("stations", {})
    check(out.get("ok") and out.get("via") == "mf" and info.get("clients") == 3 and
          sorted(sta) == ["a1:a2:a3:a4:a5:b%d" % i for i in range(3)] and
          sta["a1:a2:a3:a4:a5:b0"].get("Interface") == "SSID5",
          "GET_STA_INFO list is counted, stations that left it are gone: %s" % sorted(sta))
    mf_answers["GET_STA_INFO"] = mf_error

    # 8. alarms: MF event 30 to history; ZSCP event 12 raise and clear
    send_event(30, json.dumps({"sn": "ZTEGFAKE0001", "alarmid": "1"}).encode())
    # stock shape: zscp_alarm_json_create_wifi_name_conflict = {SSID_NAME, BSSID}
    raise_ = {"eventName": "FSU_WIFI_NAME_CONFLICT", "eventType": "ALARM", "timeInterval": "0",
              "parameters": {"SSID_NAME": "mock-1", "BSSID": "AA:BB:CC:00:00:01"},
              "sn": "ZTEGFAKE0001"}
    send_event(12, cjson_print(raise_))
    time.sleep(0.5)
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    act = info.get("alarms_active", [])
    check(rc == 0 and len(info.get("alarms", [])) == 2 and len(act) == 1 and
          act[0].get("eventName") == "FSU_WIFI_NAME_CONFLICT", "alarm history 2, ZSCP alarm active")
    check(slave_entry(SLAVE_MAC17).get("alarms_active") == 1, "list shows 1 active alarm")
    send_event(12, cjson_print(dict(raise_, eventName="FSU_WIFI_NAME_CONFLICT_CLEAR")))
    time.sleep(0.5)
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    check(info.get("alarms_active") == [] and len(info.get("alarms", [])) == 3,
          "_CLEAR clears the active alarm, history keeps it")

    # 8b. instances: name + BSSID (WiFi) or name + reason (PON)
    def wifi(bssid, ssid="mock-1", clear=False, name="FSU_WIFI_NAME_CONFLICT"):
        return dict(raise_, eventName=name + ("_CLEAR" if clear else ""),
                    parameters={"SSID_NAME": ssid, "BSSID": bssid})

    def active():
        time.sleep(0.5)
        return ubus("info", {"mac": SLAVE_MAC17})[1].get("alarms_active", [])

    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:01")))
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:02")))
    act = active()
    check(len(act) == 2, "two BSSIDs of one alarm name are two active instances")
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:02", ssid="mock-2")))
    act = active()
    check(len(act) == 2 and any(a["parameters"]["SSID_NAME"] == "mock-2" for a in act),
          "re-raise of one instance replaces it, no duplicate")
    send_event(12, cjson_print(wifi("aa:bb:cc:00:00:01", ssid="renamed", clear=True)))
    act = active()
    check(len(act) == 1 and act[0]["parameters"]["BSSID"] == "AA:BB:CC:00:00:02",
          "_CLEAR clears only the matching BSSID (case-insensitive, new SSID name)")
    check(slave_entry(SLAVE_MAC17).get("alarms_active") == 1, "list shows 1 active after one clear")
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:09", clear=True)))
    check(len(active()) == 1, "_CLEAR for an unknown BSSID leaves the others active")
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:01", name="FSU_WIFI_BSSID_CONFLICT")))
    check(len(active()) == 2, "BSSID_CONFLICT with same BSSID is a separate alarm")
    send_event(12, cjson_print(dict(raise_, eventName="FSU_WIFI_NAME_CONFLICT_CLEAR",
                                    parameters={})))
    act = active()
    check(len(act) == 1 and act[0]["eventName"] == "FSU_WIFI_BSSID_CONFLICT",
          "_CLEAR without BSSID clears every instance of that name only")
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:01", clear=True,
                                    name="FSU_WIFI_BSSID_CONFLICT")))
    check(active() == [], "BSSID_CONFLICT_CLEAR clears it")
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:03")))
    send_event(12, cjson_print(wifi("AA:BB:CC:00:00:04")))
    check(len(active()) == 2, "two instances before zero-BSSID clear")
    send_event(12, cjson_print(wifi("00:00:00:00:00:00", clear=True)))
    check(active() == [], "_CLEAR with all-zero BSSID clears every instance")
    long_name = "X" * 300 + "PON_EXCEPTION"
    send_event(12, cjson_print({"eventName": long_name, "eventType": "ALARM",
                                "parameters": {"reason": "lowercase-" + "r" * 300}}))
    time.sleep(0.5)
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    check(rc == 0 and info.get("alarms_active") == [],
          "over-long alarm name is not kept active, daemon still answers")

    def pon(reason, power, clear=False):
        return {"eventName": "FSU_UPLINK_PON_EXCEPTION" + ("_CLEAR" if clear else ""),
                "eventType": "ALARM", "timeInterval": "0", "sn": "ZTEGFAKE0001",
                "parameters": {"reason": reason, "power": power, "threshold": "-27.00--8.00"}}

    send_event(12, cjson_print(pon("TRANSMIT_OPTICAL_POWER", "9.10")))
    send_event(12, cjson_print(pon("RECEIVE_OPTICAL_POWER", "-29.50")))
    check(len(active()) == 2, "PON TX and RX exceptions are two instances")
    send_event(12, cjson_print(pon("RECEIVE_OPTICAL_POWER", "-20.00", clear=True)))
    act = active()
    check(len(act) == 1 and act[0]["parameters"]["reason"] == "TRANSMIT_OPTICAL_POWER",
          "PON _CLEAR with other power clears only its reason")
    send_event(12, cjson_print(pon("TRANSMIT_OPTICAL_POWER", "2.00", clear=True)))
    check(active() == [], "PON TX _CLEAR clears the last one")
    send_event(12, cjson_print({"eventName": "STA_WLAN_DEV_REFUSED", "eventType": "EVENT",
                                "timeInterval": "0", "parameters": {"reason": "MaxLimit"},
                                "DeviceId_MAC": "A1A2A3A4A5A6", "sn": "ZTEGFAKE0001"}))
    check(active() == [], "EVENT type goes to history only")

    # 8c. MF event 30 AP_UPLINK_PON_EXCEPTION (cspd via mf_agent, cJSON_Print):
    # last exception per reason, never active, history kept, no ack
    def ap_pon(reason, power, thr="-22.00-0.00", name="AP_UPLINK_PON_EXCEPTION"):
        return {"eventName": name, "eventType": "ALARM", "timeInterval": "0",
                "parameters": {"reason": reason, "power": power, "threshold": thr},
                "sn": "ZTEGFAKE0001"}

    def uinfo():
        time.sleep(0.5)
        return ubus("info", {"mac": SLAVE_MAC17})

    nhist = len(uinfo()[1].get("alarms", []))
    # same connection kept open: stock master writes nothing back for event 30
    c = connect_master(SLAVE_IP)
    c.sendall(frame(2, bytes.fromhex(SLAVE_MAC) + struct.pack(">I", 30) +
                    cjson_print(ap_pon("RECEIVE_OPTICAL_POWER", "-23.10"))))
    c.settimeout(1.0)
    try:
        back = c.recv(64)
        how = "eof" if back == b"" else "data"
    except socket.timeout:
        back, how = b"", "timeout"
    check(how == "timeout", "no ack is sent for event 30, connection kept open: %s %r" %
          (how, back[:16]))
    # the same connection still takes a frame (TX reason, checked below)
    try:
        c.sendall(frame(2, bytes.fromhex(SLAVE_MAC) + struct.pack(">I", 30) +
                        cjson_print(ap_pon("TRANSMIT_OPTICAL_POWER", "-4.50", "-4.00-0.00"))))
        sent2 = True
    except OSError:
        sent2 = False
    time.sleep(0.5)
    c.close()
    check(sent2, "second event 30 written on the same connection")
    rc, info, _ = uinfo()
    up = info.get("uplink_pon", {})
    hist = info.get("alarms", [])
    check(rc == 0 and len(hist) >= 2 and
          all(h.get("event") == 30 and h.get("eventName") == "AP_UPLINK_PON_EXCEPTION"
              for h in hist[-2:]) and
          [h.get("parameters", {}).get("power") for h in hist[-2:]] == ["-23.10", "-4.50"] and
          len(hist) == min(nhist + 2, 32),
          "event 30 AP_UPLINK_PON_EXCEPTION goes to history raw")
    r = up.get("RECEIVE_OPTICAL_POWER", {})
    check(r.get("power") == "-23.10" and r.get("threshold") == "-22.00-0.00" and
          r.get("reason") == "RECEIVE_OPTICAL_POWER" and r.get("count") == 1 and r.get("time"),
          "uplink_pon.RECEIVE_OPTICAL_POWER keeps power, threshold, time, count 1: %s" % up)
    check(info.get("alarms_active") == [], "AP_UPLINK_PON_EXCEPTION is not active (stock has no clear)")
    tx = up.get("TRANSMIT_OPTICAL_POWER", {})
    check(tx.get("count") == 1 and tx.get("power") == "-4.50",
          "second frame on the same connection handled: %s" % tx)
    ent = slave_entry(SLAVE_MAC17)
    check(ent.get("uplink_pon") == 2 and
          ent.get("uplink_pon_time", 0) >= r.get("time", 1 << 62),
          "list shows uplink_pon 2 and the newest time: %s" % ent)
    raw = ubus_raw("info", {"mac": SLAVE_MAC17})
    check(raw.count('"uplink_pon"') == 1 and raw.count('"alarms_active"') == 1 and
          '"uplink_pon_time"' not in raw,
          "info: uplink_pon and alarms_active once each (no list counts)")
    send_event(30, cjson_print(ap_pon("RECEIVE_OPTICAL_POWER", "-40.00")))
    rc, info, _ = uinfo()
    up = info.get("uplink_pon", {})
    check(len(up) == 2 and up.get("RECEIVE_OPTICAL_POWER", {}).get("count") == 2 and
          up["RECEIVE_OPTICAL_POWER"].get("power") == "-40.00" and
          up.get("TRANSMIT_OPTICAL_POWER", {}).get("count") == 1 and
          up["TRANSMIT_OPTICAL_POWER"].get("threshold") == "-4.00-0.00",
          "TX and RX are two keys, repeat counts up and keeps the newest power")
    check(slave_entry(SLAVE_MAC17).get("uplink_pon") == 2, "list shows uplink_pon 2")
    long = "R" * 300
    send_event(30, cjson_print(ap_pon(long, "P" * 300, "T" * 300)))
    rc, info, _ = uinfo()
    up = info.get("uplink_pon", {})
    lk = [k for k in up if k.startswith("RRR")]
    check(rc == 0 and len(lk) == 1 and len(lk[0]) == 63 and
          len(up[lk[0]]["power"]) == 63 and len(up[lk[0]]["threshold"]) == 63,
          "300-char reason, power, threshold cut to 63, daemon still answers")
    send_event(30, cjson_print(ap_pon("lower_case", "-1.00")))
    send_event(30, cjson_print(ap_pon("FIFTH_REASON", "-1.00")))
    rc, info, _ = uinfo()
    up = info.get("uplink_pon", {})
    check(len(up) == 4 and "LOWER_CASE" in up and up["LOWER_CASE"]["reason"] == "lower_case" and
          "FIFTH_REASON" not in up, "other reasons keyed uppercased, at most 4 kept")
    before = dict(up)
    send_event(30, cjson_print(ap_pon("RECEIVE_OPTICAL_POWER", "-30.00",
                                      name="ONT_UPLINK_PON_EXCEPTION")))
    send_event(30, cjson_print({"eventName": "AP_UPLINK_PON_EXCEPTION", "eventType": "ALARM",
                                "timeInterval": "0", "sn": "ZTEGFAKE0001"}))
    send_event(30, cjson_print({"eventName": "AP_UPLINK_PON_EXCEPTION", "eventType": "ALARM",
                                "parameters": "not-an-object", "sn": "ZTEGFAKE0001"}))
    rc, info, _ = uinfo()
    hist = info.get("alarms", [])
    check(rc == 0 and info.get("uplink_pon") == before and
          [h.get("eventName") for h in hist[-3:]] == ["ONT_UPLINK_PON_EXCEPTION",
                                                     "AP_UPLINK_PON_EXCEPTION",
                                                     "AP_UPLINK_PON_EXCEPTION"],
          "unknown MF alarm name and bodies without parameters go to history only")
    # the FSU twin on event 12 is the only raise/clear; it leaves uplink_pon alone
    send_event(12, cjson_print(pon("RECEIVE_OPTICAL_POWER", "-40.00")))
    rc, info, _ = uinfo()
    check(len(info.get("alarms_active", [])) == 1 and info.get("uplink_pon") == before,
          "FSU twin raise is active, uplink_pon unchanged")
    send_event(12, cjson_print(pon("RECEIVE_OPTICAL_POWER", "-18.00", clear=True)))
    rc, info, _ = uinfo()
    check(info.get("alarms_active") == [] and info.get("uplink_pon") == before,
          "FSU twin _CLEAR clears the active entry, uplink_pon kept")

    # 9. perf without 44 in master_cap (the default): refused at once
    n0, t0 = len(srv.events), time.time()
    rc, out, _ = ubus("perf", {"mac": SLAVE_MAC17, "field": 19})
    err = (out or {}).get("error", "")
    check(rc == 8 and "zmesh.roompon.master_cap" in err and "register again" in err and
          time.time() - t0 < 2 and len(srv.events) == n0,
          "perf without 44 in master_cap refused at once, nothing sent: %s" % err)

    # 10. guards and validation
    n0 = len(srv.events)
    rc, _, _ = ubus("reset", {"mac": SLAVE_MAC17, "confirm": "factory-reset"})
    check(rc != 0, "reset refused (allow_reset 0)")
    rc, _, _ = ubus("set_wifi", {"mac": SLAVE_MAC17, "params": {"SSIDIndex": "1"}, "confirm": "set"})
    check(rc != 0, "set_wifi refused (allow_wifi_set 0)")
    rc, _, _ = ubus("set_radio", {"mac": SLAVE_MAC17, "params": {"RadioType": "5G", "Enable": "1"},
                                  "confirm": "set"})
    check(rc != 0, "set_radio refused (allow_mf_set 0)")
    for cmd in ("SET_SFU_RECOVERY", "SET_SFU_REBOOT", "SET_SFU_IPTV_PORT", "SET_SFU_UPGRADE"):
        rc, _, _ = ubus("mf", {"mac": SLAVE_MAC17, "cmd": cmd})
        check(rc != 0, "mf refuses %s" % cmd)
    rc, out, _ = ubus("mf", {"mac": SLAVE_MAC17, "cmd": "SET_FU_LOCKNET_INFO",
                             "params": {"LockStatus": "1"}, "confirm": "set"})
    check(rc != 0, "mf SET_* refused with allow_mf_set 0")
    for cmd in ("TRIGGER_WHOLE_NET_WIFI_CHANNEL_AUTO_SELECT", "START_SEGMENT_SPEED"):
        rc, out, _ = ubus("mf", {"mac": SLAVE_MAC17, "cmd": cmd, "confirm": "set"})
        check(rc != 0 and "allow_mf_set" in (out or {}).get("error", ""),
              "mf %s refused with allow_mf_set 0" % cmd)
    rc, out, _ = ubus("push", {"mac": SLAVE_MAC17, "event": 5, "hex": "00000001"})
    check(rc != 0 and "raw" in (out or {}).get("error", ""), "push needs confirm \"raw\"")
    rc, out, _ = ubus("push", {"mac": SLAVE_MAC17, "event": 5, "hex": "00000001",
                               "confirm": "set"})
    check(rc != 0, "push refuses confirm other than \"raw\"")
    rc, out, _ = ubus("reboot", {"mac": SLAVE_MAC17})
    check(rc != 0 and out and "confirm" in out.get("error", ""), "reboot needs confirm")
    rc, out, _ = ubus("mf", {"mac": SLAVE_MAC17, "cmd": "GET_FU_RADIO_INFO",
                             "params": {"RadioType": {"x": 1}}})
    check(rc != 0, "mf refuses an object value")
    rc, out, _ = ubus("radio", {"mac": SLAVE_MAC17, "radio": "6G"})
    check(rc != 0, "radio refuses RadioType 6G")
    time.sleep(1)
    check(len(srv.events) == n0, "nothing sent for refused calls")
    rc, out, evs = call(srv, "push", SLAVE_MAC17, {"event": 5, "hex": "00000001",
                                                   "confirm": "raw"})
    check(rc == 0 and evs and evs[0][1] == 5 and evs[0][2] == bytes.fromhex("00000001"),
          "push with confirm \"raw\" sends the raw event")

    # 11. mf passthrough: RadioType ALL default, key/value spelling normalised
    mf_answers["GET_FU_RADIO_INFO"] = lambda P: {"Result": "0", "return_Parameter": {
        "Status": "0", "CmdType": "GET_FU_RADIO_INFO", "SequenceId": P.get("SequenceId"),
        "radioInfo": [{"RadioType": "2.4G", "Channel": "6"}]}}
    rc, out, evs = call(srv, "mf", SLAVE_MAC17, {"cmd": "GET_FU_RADIO_INFO"})
    P = jbody(evs[0]).get("Parameter", {}) if evs else {}
    check(P.get("RadioType") == "ALL" and rc == 0 and out.get("ok") and out.get("via") == "mf",
          "mf GET_FU_RADIO_INFO gets RadioType ALL")
    mf_answers["GET_WIFI_NEIGHBOR"] = lambda P: {"Result": "0", "return_Parameter": {
        "Status": "0", "CmdType": "GET_WIFI_NEIGHBOR", "SequenceId": P.get("SequenceId")}}
    rc, out, evs = call(srv, "neighbor", SLAVE_MAC17, {"params": {"radiotype": "5g"}})
    P = jbody(evs[0]).get("Parameter", {}) if evs else {}
    check(P.get("RadioType") == "5G" and rc == 0 and out.get("ok"),
          "neighbor: radiotype 5g -> RadioType 5G")

    # 12. upgrade: confirm, image guard, URL, HTTP download, result in event 33
    bad = os.path.join(WORK, "bad.bin")
    with open(bad, "wb") as f:
        f.write(b"\0" * 1024)
    rc, _, _ = ubus("upgrade", {"mac": SLAVE_MAC17, "path": bad, "confirm": "upgrade"})
    check(rc != 0, "upgrade refuses a non-stock image")
    other = os.path.join(WORK, "other.bin")
    ohdr = bytearray(0x240)
    ohdr[0:12] = bytes.fromhex("999999994444444455555555")
    ohdr[0x180:0x180 + 26] = b"ZXHN G7615 V5 V3.0.6P3N3 "
    with open(other, "wb") as f:
        f.write(bytes(ohdr) + b"\0" * 64)
    rc, _, _ = ubus("upgrade", {"mac": SLAVE_MAC17, "path": other, "confirm": "upgrade"})
    check(rc != 0, "upgrade refuses an image of another model than the slave's DeviceType")
    img = os.path.join(WORK, "fw.bin")
    hdr = bytearray(0x240)
    hdr[0:12] = bytes.fromhex("999999994444444455555555")
    hdr[0x180:0x180 + 25] = b"ZXHN G1615 UNI V3.0.6P4N2"
    payload = bytes(hdr) + os.urandom(200000)
    with open(img, "wb") as f:
        f.write(payload)
    rc, _, _ = ubus("upgrade", {"mac": SLAVE_MAC17, "path": img})
    check(rc != 0, "upgrade needs confirm")
    t0 = time.time()
    rc, out, evs = call(srv, "upgrade", SLAVE_MAC17, {"path": img, "confirm": "upgrade"})
    check(rc == 0 and out.get("ok") and out.get("state") == "started" and
          time.time() - t0 < 5, "upgrade returns 'started' at once")
    up = evs[0] if evs else None
    if up:
        P = jbody(up)["Parameter"]
        url = P.get("UpgURL")
        check(P.get("CmdType") == "SET_SFU_UPGRADE" and P.get("AutoReboot") == "1" and
              P.get("SequenceId") == out.get("seq") and
              url and url.startswith("http://127.0.0.1:23080/fw/"), "SET_SFU_UPGRADE with UpgURL %s" % url)
        # a request from another address is closed unanswered, without a fork
        try:
            src = socket.create_connection(("127.0.0.1", 23080), timeout=5,
                                           source_address=("127.0.0.3", 0))
            src.sendall(("GET %s HTTP/1.0\r\n\r\n" % url.split(":23080")[1]).encode())
            got = src.recv(64)
            src.close()
        except ConnectionResetError:
            got = b""
        except Exception as e:
            got = ("error %s" % e).encode()
        check(got == b"", "image refused to another host (closed): %r" % got[:40])
        # the file grows after it was checked: not a byte past Content-Length
        with open(img, "ab") as f:
            f.write(b"grown" * 1000)
        s = socket.create_connection(("127.0.0.1", 23080), timeout=5, source_address=(SLAVE_IP, 0))
        s.sendall(("GET %s HTTP/1.0\r\nHost: x\r\n\r\n" % url.split(":23080")[1]).encode())
        data = b""
        while True:
            c = s.recv(65536)
            if not c:
                break
            data += c
        s.close()
        body = data.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in data else b""
        check(body == payload, "slave downloads the exact image (%d bytes)" % len(body))
        os.truncate(img, len(payload))
        image_children_test(url.split(":23080")[1], payload)
        rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
        check(info.get("upgrade", {}).get("state") == "started", "info.upgrade state started")
        # a report with another SequenceId does not finish it
        send_event(33, json.dumps({"Result": "0", "return_Parameter": {
            "Status": "0", "CmdType": "SET_SFU_UPGRADE", "SequenceId": "99999"}}).encode())
        time.sleep(0.3)
        send_event(33, json.dumps({"Result": "0", "return_Parameter": {
            "Status": "0", "CmdType": "SET_SFU_UPGRADE", "Message": "ok",
            "SequenceId": P.get("SequenceId")}}).encode())
        time.sleep(0.5)
        rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
        u = info.get("upgrade", {})
        check(u.get("state") == "done" and u.get("seq") == P.get("SequenceId") and
              u.get("message") == "ok", "event 33 matched by SequenceId: upgrade done")

    # 13. robustness: bad length, bad zlib, unknown slave event, oversized
    for bad_bytes in (b"\x7f\xff\xff\xff\x01", frame(0, b"notzlib"), frame(2, b"\x01\x02"),
                      frame(1, b"{not json")):
        try:
            s = connect_master()
            s.sendall(bad_bytes)
            s.settimeout(2)
            try:
                s.recv(16)
            except socket.timeout:
                pass
            s.close()
        except Exception:
            pass
    s = connect_master()
    s.sendall(frame(2, bytes.fromhex("DEADBEEF0001") + struct.pack(">I", 30) + b"{}"))
    s.close()
    send_event(44, b"\x01\x02")          # short perf frame
    time.sleep(0.5)
    rc, st, _ = ubus("status")
    check(rc == 0 and st["frames_bad"] >= 4 and st["slaves"] == 1,
          "daemon alive after bad input, bad=%s" % (st or {}).get("frames_bad"))

    # 14. daemon restart keeps the registration (state file, mode 0600, as received)
    d = procs.pop()
    d.terminate()
    d.wait(5)
    os.chmod(state, 0o644)      # as older versions wrote it
    n0 = len(srv.events)
    start_daemon()
    body = srv.wait_ev(5, n0)
    check(body == LED_ON and [e[1] for e in srv.events[n0:]] == [5],
          "restored slave gets only the WAN LED on once at start: %s" %
          [(e[1], e[2].hex()) for e in srv.events[n0:]])
    rc, lst, _ = ubus("list")
    sl = (lst or {}).get("slaves", [])
    check(rc == 0 and len(sl) == 1 and sl[0]["mac"] == SLAVE_MAC17 and sl[0]["registered"]
          and sl[0].get("SN") == "ZTEGFAKE0001", "slave restored after a daemon restart")
    mode = os.stat(state).st_mode & 0o777
    check(mode == 0o600, "state file mode 0600: %s" % oct(mode))
    check(FAKE_VRDAT in open(state).read(), "state file keeps the report as received")

    # 15. resync re-sends the pushes, forget removes the slave
    n0 = len(srv.events)
    ubus("resync", {"mac": SLAVE_MAC17})
    evs = srv.wait(n0 + 4)
    check([e[1] for e in evs[n0:n0 + 4]] == [11, 5, 13, 14], "resync re-sends 11,5,13,14")
    rc, _, _ = ubus("forget", {"mac": SLAVE_MAC17})
    rc2, lst, _ = ubus("list")
    check(rc == 0 and lst["slaves"] == [], "forget removes the slave")
    check(json.load(open(state)) == [], "forget clears the state file")

    zscp_tests(restart_with)
    wan_cap_tests(restart_with, srv)
    reboot_tests()
    module_tests(conf, opts, srv)


def rpc(method):
    return json.loads(ipc({"jsonrpc": "2.0", "id": 1, "method": method}))


def module_tests(conf, opts, srv):
    mods = rpc("zmesh.modules.list").get("result", {})
    check(any(m.get("id") == "zte_oem" for m in mods.get("modules", [])),
          "zte_oem module loaded (%s)" % ("plugin" if os.environ.get("RP_MODDIR") else "builtin"))
    if MODE == "mgmt":
        refused = [m for m in ("zmesh.status", "zmesh.dashboard", "zmesh.nodes.list", "zmesh.pair",
                               "zmesh.sync", "zmesh.reload", "zmesh.node.action", "zmesh.roam.status")
                   if rpc(m).get("error", {}).get("code") == -32002]
        check(len(refused) == 8, "mgmt-only: Mesh calls refused with -32002: %s" % refused)
    else:
        raw = ipc({"jsonrpc": "2.0", "id": 1, "method": "zmesh.nodes.list"})
        nodes = json.loads(raw).get("result", {}).get("nodes", [])
        ours = [n for n in nodes if str(n.get("serial_number", n.get("sn", ""))).startswith("ZTEGFAKE")
                or "ZTEGFAKE" in json.dumps(n)]
        check(ours and all("zte_oem" in json.dumps(n) for n in ours),
              "controller: registered slaves are zte_oem nodes (%d)" % len(ours))
    # 22. (zmeshd) a changed config takes effect on SIGHUP, the
    # module restarts with it; zmesh-ctl mod-call reaches the module
    opts["mf_timeout"] = "7"
    write_conf(conf, opts)
    procs[-1].send_signal(1)
    time.sleep(1.5)
    rc, st, _ = ubus("status")
    check(rc == 0 and st and st.get("mf_timeout") == 7 and st.get("listening"),
          "SIGHUP: config read again, mf_timeout %s" % (st or {}).get("mf_timeout"))
    r = subprocess.run([os.path.join(QROOT, "zmesh-ctl"), "--sock", SOCK, "mod-call",
                        "zte_oem", '{"op":"status"}'], capture_output=True, text=True,
                       timeout=10)
    res = json.loads(r.stdout or "{}").get("result", {})
    check(r.returncode == 0 and res.get("status") == 0 and
          res.get("data", {}).get("port") == 23003, "zmesh-ctl mod-call zte_oem status")
    res, _ = mod_call({"op": "nosuch"})
    check(res.get("status") == 3, "unknown op: status 3 (METHOD_NOT_FOUND)")
    res, _ = mod_call({"op": "result", "ticket": 999999})
    check(res.get("status") == 4, "unknown ticket: status 4 (NOT_FOUND)")
    # disabled: listener closed, calls refused, status still answers
    opts["enabled"] = "0"
    write_conf(conf, opts)
    procs[-1].send_signal(1)
    time.sleep(1.5)
    rc, st, _ = ubus("status")
    res, _ = mod_call({"op": "list"})
    refused = False
    try:
        socket.create_connection(MASTER, timeout=2).close()
    except OSError:
        refused = True
    check(refused and res.get("status") == 4, "enabled 0: 23003 closed, list refused")
    opts["enabled"] = "1"
    write_conf(conf, opts)
    procs[-1].send_signal(1)
    time.sleep(1.5)
    rc, st, _ = ubus("status")
    check(rc == 0 and st and st.get("listening"), "enabled again: listening")


def zscp_tests(restart_with):
    # 16. Z1 lists no MF: queries go over ZSCP (event 17 / 16), via zscp
    z1 = ZscpSlave(Z1_IP, Z1_MAC)
    s1 = SlaveServer(Z1_IP, z1, Z1_MAC)
    s1.start()
    register(Z1_IP, Z1_MAC, Z1_MAC17, NO_MF)
    s1.wait(4)
    e = slave_entry(Z1_MAC17)
    check(e.get("zscp") and not e.get("mf") and e.get("online"), "Z1: ZSCP, no MF, online")

    rc, out, evs = call(s1, "sfu_info", Z1_MAC17)
    ev = evs[0] if evs else None
    req = jbody(ev) if ev and ev[1] == 17 else {}
    P = req.get("parameter", {})
    check(ev is not None and ev[0] == 2 and ev[1] == 17 and not ev[2].endswith(b"\0"),
          "sfu_info goes out as event 17, type 2, no NUL")
    check("Parameter" not in req and isinstance(req.get("id"), str) and
          P.get("CmdType") == "GET_FSU_INFO" and P.get("MAC") == Z1_MAC and
          isinstance(P.get("SequenceId"), str) and all(isinstance(v, str) for v in P.values()),
          "event 17 body: string id, lowercase parameter, MAC = slave 12 hex upper: %s" % req)
    check(rc == 0 and out.get("ok") and out.get("via") == "zscp" and "mf" not in out and
          out["response"]["result"]["FSUList"]["Num"] == "1", "sfu_info answered over event 16")
    rc, info, _ = ubus("info", {"mac": Z1_MAC17})
    check(rc == 0 and info.get("sfu_info", {}).get("CpuPercent") == "9",
          "GET_FSU_INFO FSUList cached as sfu_info")

    z1.n_sta = 120          # > 16256 bytes of text: compressed answer
    rc, out, evs = call(s1, "clients", Z1_MAC17)
    P = jbody(evs[0]).get("parameter", {}) if evs else {}
    check(P.get("CmdType") == "GET_EX_STA_INFO" and "MAC" not in P,
          "clients = GET_EX_STA_INFO without MAC (MAC there filters a station)")
    lst = ((out.get("response") or {}).get("result") or {}).get("List", [])
    check(rc == 0 and out.get("ok") and len(lst) == 120,
          "compressed event 16 (0x00 + zlib) inflated, %d stations" % len(lst))
    rc, out, evs = call(s1, "ext_clients", Z1_MAC17, {"params": {"MAC": "a1:a2:a3:a4:00:01"}})
    P = jbody(evs[0]).get("parameter", {}) if evs else {}
    check(P.get("MAC") == "A1A2A3A40001" and out.get("ok"), "ext_clients with one station MAC")

    rc, out, evs = call(s1, "wifi", Z1_MAC17)
    P = jbody(evs[0]).get("parameter", {}) if evs else {}
    check(P.get("CmdType") == "GET_FSU_WLAN_SSID_INFO", "wifi = GET_FSU_WLAN_SSID_INFO")
    check(rc == 0 and out.get("ok") and
          out["response"]["result"]["FSUList"]["List"][0]["PWD"] == FAKE_PSK,
          "wifi answer passed through with PWD")
    rc, info, _ = ubus("info", {"mac": Z1_MAC17})
    e16 = info.get("events", {}).get("16", {})
    check(rc == 0 and e16.get("hex") and e16.get("len", 0) > 0, "event 16 body kept as hex")

    rc, out, evs = call(s1, "radio", Z1_MAC17)
    P = jbody(evs[0]).get("parameter", {}) if evs else {}
    check(P.get("CmdType") == "GET_FSU_WLAN_RADIO_INFO" and P.get("RadioType") == "ALL",
          "radio = GET_FSU_WLAN_RADIO_INFO RadioType ALL")
    check(rc == 0 and out.get("ok") and len(out["response"]["result"]["FSUList"]["radioinfo"]) == 2,
          "radio answer passed through")
    for m, c in (("lan_info", "GET_FSU_LAN_INFO"), ("pon_info", "GET_FSU_UPPON_INFO")):
        rc, out, evs = call(s1, m, Z1_MAC17)
        P = jbody(evs[0]).get("parameter", {}) if evs else {}
        check(P.get("CmdType") == c and rc == 0 and out.get("ok"), "%s = %s" % (m, c))
    n0 = len(s1.events)
    rc, out, _ = ubus("neighbor", {"mac": Z1_MAC17})
    check(rc != 0 and len(s1.events) == n0, "neighbor ALL refused without MF (ZSCP takes one band)")
    rc, out, evs = call(s1, "neighbor", Z1_MAC17, {"radio": "2.4G"})
    P = jbody(evs[0]).get("parameter", {}) if evs else {}
    check(P.get("CmdType") == "GET_WIFI_NEIGHBOR" and P.get("RadioType") == "2.4G" and
          "ScanType" not in P and out.get("ok"), "neighbor 2.4G over ZSCP, no ScanType")

    z1.fail_next = True
    rc, out, evs = call(s1, "sfu_info", Z1_MAC17)
    check(rc == 0 and out.get("ok") is False and out.get("response") and
          out.get("status") == -1 and "Status -1" in out.get("error", ""),
          "Status -1 answer reported as not ok")

    n0 = len(s1.events)
    rc, out, _ = ubus("reboot", {"mac": Z1_MAC17, "confirm": "reboot"})
    check(rc != 0, "reboot refused without MF (no ZSCP reboot)")
    rc, out, _ = ubus("upgrade", {"mac": Z1_MAC17, "path": "/nonexistent", "confirm": "upgrade"})
    check(rc != 0 and out and "MF" in out.get("error", ""), "upgrade refused without MF")
    rc, out, _ = ubus("mf", {"mac": Z1_MAC17, "cmd": "GET_SFU_INFO"})
    check(rc != 0, "mf passthrough refused without MF")
    time.sleep(1)
    check(len(s1.events) == n0, "nothing sent for refused calls")

    # 17. Z2 lists MF, its mf_mqtt answers Status -3: each call falls back to ZSCP
    z2 = ZscpSlave(Z2_IP, Z2_MAC)
    s2 = SlaveServer(Z2_IP, z2, Z2_MAC, mf=mf_error)
    s2.start()
    register(Z2_IP, Z2_MAC, Z2_MAC17, SLAVE_HANDLED)
    s2.wait(4)
    t0 = time.time()
    rc, out, evs = call(s2, "wifi", Z2_MAC17, n=2)
    check([e[1] for e in evs] == [31, 17] and out.get("ok") and out.get("via") == "zscp"
          and out.get("mf", {}).get("status") == -3 and time.time() - t0 < 5,
          "MF Status -3 answer falls back at once to ZSCP: %s" % [e[1] for e in evs])
    rc, out, evs = call(s2, "radio", Z2_MAC17, {"radio": "5G"}, n=2)
    P0 = jbody(evs[0]).get("Parameter", {}) if evs else {}
    P1 = jbody(evs[1]).get("parameter", {}) if len(evs) > 1 else {}
    check(P0.get("RadioType") == "5G" and P1.get("RadioType") == "5G" and out.get("via") == "zscp",
          "radio 5G: MF RadioType 5G, then ZSCP RadioType 5G")
    rc, out, evs = call(s2, "neighbor", Z2_MAC17)
    time.sleep(0.5)
    check(s2.events[-1][1] == 31 and not out.get("ok") and out.get("via") == "mf",
          "neighbor ALL: no ZSCP fallback (one band only)")

    force_upgrade_test(s2)

    # 18. settings (allow_wifi_set, allow_mf_set), offline and rejoin, force_channel
    restart_with("\toption allow_wifi_set '1'\n\toption allow_mf_set '1'\n"
                 "\toption offline_timeout '10'\n")
    # after a restart slaves are offline until they talk; Z2 answers the MF/ZSCP calls
    n0 = len(s2.events)
    rc, out, _ = ubus("set_wifi", {"mac": Z2_MAC17, "params": {"SSIDIndex": "1", "SSID": "x"}})
    check(rc != 0 and len(s2.events) == n0, "set_wifi needs confirm")
    rc, out, _ = ubus("set_wifi", {"mac": Z2_MAC17, "params": {"SSIDIndex": "1", "ENCRYPT": "0"},
                                   "confirm": "set"})
    check(rc != 0 and len(s2.events) == n0, "set_wifi ENCRYPT 0 refused (MF 1 = open)")
    rc, out, evs = call(s2, "set_wifi", Z2_MAC17, {"params": {
        "SSIDIndex": 1, "SSID": "new-ssid", "SSIDAdvertisementEnabled": True}, "confirm": "set"}, n=2)
    P0 = jbody(evs[0]).get("Parameter", {}) if evs else {}
    P1 = jbody(evs[1]).get("parameter", {}) if len(evs) > 1 else {}
    check(P0.get("CmdType") == "SET_FU_WIFI_INFO" and P0.get("SSIDIndex") == "1" and
          P0.get("SSIDAdvertisementEnabled") == "true" and
          P1.get("CmdType") == "SET_FSU_WLAN_SSID_INFO" and P1.get("SSID") == "new-ssid" and
          all(isinstance(v, str) for v in P1.values()) and out.get("ok") and
          out.get("via") == "zscp", "set_wifi: MF error Status, then ZSCP SSID set")
    rc, out, evs = call(s2, "set_wifi", Z2_MAC17, {"params": {
        "SSIDIndex": "1", "ENCRYPT": "4", "PWD": FAKE_PSK}, "confirm": "set"})
    time.sleep(0.5)
    P0 = jbody(evs[0]).get("Parameter", {}) if evs else {}
    check(P0.get("PWD") == FAKE_PSK and s2.events[-1][1] == 31 and not out.get("ok") and
          out.get("via") == "mf", "set_wifi with ENCRYPT: MF only, no ZSCP translation")
    rc, out, evs = call(s2, "set_radio", Z2_MAC17, {"params": {
        "RadioType": "2.4G", "Channel": 6, "FrequencyWidth": "20M"}, "confirm": "set"}, n=2)
    P1 = jbody(evs[1]).get("parameter", {}) if len(evs) > 1 else {}
    check(P1.get("CmdType") == "SET_FSU_WLAN_RADIO_INFO" and P1.get("Channel") == "6" and
          out.get("via") == "zscp", "set_radio: MF error, then ZSCP radio set")
    n0 = len(s2.events)
    rc, out, _ = ubus("set_radio", {"mac": Z2_MAC17, "params": {"RadioType": "5G",
                                    "TransmitPower": "50"}, "confirm": "set"})
    check(rc != 0 and len(s2.events) == n0, "set_radio checks TransmitPower")
    rc, out, evs = call(s2, "set_radio", Z2_MAC17, {"params": {
        "RadioType": "5G", "Channel": "14"}, "confirm": "set"})
    time.sleep(0.5)
    check(s2.events[-1][1] == 31 and out.get("via") == "mf" and not out.get("ok"),
          "set_radio 5G channel 14: MF only (the ZSCP checks refuse it), no fallback")
    # channel auto-select and segment speed change the slave: confirm "set" too
    for cmd in ("TRIGGER_WHOLE_NET_WIFI_CHANNEL_AUTO_SELECT", "START_SEGMENT_SPEED"):
        n0 = len(s2.events)
        rc, out, _ = ubus("mf", {"mac": Z2_MAC17, "cmd": cmd})
        check(rc != 0 and "confirm" in (out or {}).get("error", "") and len(s2.events) == n0,
              "mf %s needs confirm \"set\"" % cmd)
        rc, out, evs = call(s2, "mf", Z2_MAC17, {"cmd": cmd, "confirm": "set"})
        P0 = jbody(evs[0]).get("Parameter", {}) if evs else {}
        check(evs and evs[0][1] == 31 and P0.get("CmdType") == cmd and out.get("via") == "mf",
              "mf %s sent with allow_mf_set 1 and confirm \"set\"" % cmd)

    # Z1 silent past offline_timeout 10 s: offline; CAP + BR0 again: registered anew
    post_json(br0_msg(Z1_IP, Z1_MAC), ip=Z1_IP)
    time.sleep(1)
    e = slave_entry(Z1_MAC17)
    check(e.get("online"), "Z1 online once it talks after the restart")
    time.sleep(17)
    e = slave_entry(Z1_MAC17)
    check(not e.get("online"), "Z1 offline after offline_timeout without frames")
    n0 = len(s1.events)
    register(Z1_IP, Z1_MAC, Z1_MAC17, NO_MF)
    s1.wait(n0 + 4)
    e = slave_entry(Z1_MAC17)
    rj = s1.events[n0:n0 + 4]
    check(e.get("online") and e.get("since", 99) < 5 and
          [x[1] for x in rj] == [11, 5, 13, 14] and rj[1][2] == LED_ON,
          "rejoin: online, registration age reset, pushes (WAN LED on) sent again")
    # BR0 alone from an online slave is not a new registration
    time.sleep(3)
    t_before = slave_entry(Z1_MAC17).get("since", 0)
    post_json(br0_msg(Z1_IP, Z1_MAC), ip=Z1_IP)
    check(t_before >= 2 and slave_entry(Z1_MAC17).get("since", 0) >= t_before,
          "BR0 alone keeps the registration")
    # Another LAN host reporting Z1's MAC does not take the online slave over
    att = "127.0.0.9"
    post_json(cap_msg(Z1_MAC17, SLAVE_HANDLED), compress="stock", ip=att)
    post_json(br0_msg(att, Z1_MAC), ip=att)
    e = slave_entry(Z1_MAC17)
    check(e.get("ip") == Z1_IP and e.get("online"),
          "BR0 for an online slave from another address is held: ip %s" % e.get("ip"))
    # A BR0_Address other than the source address is not used to send to
    post_json(br0_msg("192.0.2.1", Z1_MAC), ip=Z1_IP)
    check(slave_entry(Z1_MAC17).get("ip") == Z1_IP,
          "BR0_Address other than the source: the source is used")
    takeover_tests()

    stall_test()

    restart_with("\toption force_channel 'zscp'\n")
    rc, st, _ = ubus("status")
    check(st.get("force_channel") == "zscp", "force_channel zscp in status")
    rc, out, evs = call(s2, "sfu_info", Z2_MAC17)
    check(evs and evs[0][1] == 17 and out.get("via") == "zscp" and "mf" not in out,
          "force_channel zscp: sfu_info straight over ZSCP")
    n0 = len(s2.events)
    rc, out, _ = ubus("neighbor", {"mac": Z2_MAC17})
    check(rc != 0 and "one band" in (out or {}).get("error", "") and len(s2.events) == n0,
          "force_channel zscp: neighbor ALL refused with the ZSCP reason")
    check(st.get("mf_timeout") == 5 and st.get("zscp_timeout") == 8,
          "status shows mf_timeout 5 / zscp_timeout 8 as configured")
    restart_with("\toption mf_timeout '1'\n")
    rc, st, _ = ubus("status")
    check(st.get("mf_timeout") == 6, "mf_timeout out of range falls back to 6 s: %s" %
          st.get("mf_timeout"))


def children(pid):
    """(pid, state) of the children of pid, Z = ended but not reaped."""
    out = []
    for p in os.listdir("/proc"):
        if p.isdigit():
            try:
                st = open("/proc/%s/stat" % p).read().rsplit(")", 1)[1].split()
            except OSError:
                continue
            if int(st[1]) == pid:
                out.append((int(p), st[0]))
    return out


def wait_children(pid, n, tmo=5):
    end = time.time() + tmo
    while len(children(pid)) != n and time.time() < end:
        time.sleep(0.05)
    return children(pid)


def image_children_test(path, image):
    """12b. Each image stream is a child of zmeshd, two at most, and zmeshd
    reaps all its children itself: an ended stream frees its slot, a running
    one keeps it, no zombie stays. (Who reaps first is up to timing here;
    tests/test_zte_roompon_reap.c has both orders.)"""
    pid = procs[-1].pid
    kids = wait_children(pid, 0)
    check(kids == [], "image stream reaped after the download: %s" % kids)
    held = [socket.create_connection(("127.0.0.1", 23080), timeout=5,
                                     source_address=(SLAVE_IP, 0)) for _ in range(2)]
    kids = wait_children(pid, 2)
    check(len(kids) == 2, "two open connections, two image streams: %s" % kids)

    def refused():
        try:
            return http_get(SLAVE_IP, path) == b""
        except (ConnectionResetError, BrokenPipeError):
            return True
    check(refused(), "third connection closed while two streams run")
    held.pop().close()
    kids = wait_children(pid, 1)
    check(len(kids) == 1 and kids[0][1] != "Z", "one stream ended and reaped: %s" % kids)
    data = http_get(SLAVE_IP, path)
    check(data.split(b"\r\n\r\n", 1)[-1] == image, "its slot serves the image again")
    held.pop().close()
    n = 0
    for _ in range(6):
        wait_children(pid, 0)
        data = http_get(SLAVE_IP, path)
        n += data.split(b"\r\n\r\n", 1)[-1] == image
    check(n == 6, "six more downloads one after the other: %d complete" % n)
    kids = wait_children(pid, 0)
    check(kids == [], "no child of zmeshd left: %s" % kids)


def http_get(ip, path):
    s = socket.create_connection(("127.0.0.1", 23080), timeout=5, source_address=(ip, 0))
    s.sendall(("GET %s HTTP/1.0\r\nHost: x\r\n\r\n" % path).encode())
    data = b""
    while True:
        c = s.recv(65536)
        if not c:
            break
        data += c
    s.close()
    return data


def takeover_tests():
    """A BR0 claim for an online slave from another address is held: the
    next send to the slave's address decides (fake MACs and addresses)."""
    def fake(ip, mac):
        z = ZscpSlave(ip, mac)
        srv = SlaveServer(ip, z, mac)
        srv.start()
        register(ip, mac, ":".join(mac[i:i + 2] for i in range(0, 12, 2)).lower(), NO_MF)
        srv.wait(4)
        return srv

    def stop(srv):
        # shutdown, not only close: close does not wake the accept() thread,
        # which keeps the socket listening
        srv.running.clear()
        try:
            srv.ls.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        srv.ls.close()

    # old address dead: the claim takes over
    m1, m1_17 = "0011223344A1", "00:11:22:33:44:a1"
    s6 = fake("127.0.0.10", m1)
    post_json(br0_msg("127.0.0.11", m1), ip="127.0.0.11")
    check(slave_entry(m1_17).get("ip") == "127.0.0.10", "claim from another address held")
    stop(s6)
    ubus("resync", {"mac": m1_17})
    time.sleep(1.5)
    check(slave_entry(m1_17).get("ip") == "127.0.0.11",
          "old address dead: the held claim takes over: %s" % slave_entry(m1_17).get("ip"))
    ubus("forget", {"mac": m1_17})

    # old address alive: the claim is dropped, a later failure does not move it
    m2, m2_17 = "0011223344A2", "00:11:22:33:44:a2"
    s7 = fake("127.0.0.12", m2)
    post_json(br0_msg("127.0.0.13", m2), ip="127.0.0.13")
    ubus("resync", {"mac": m2_17})
    time.sleep(1.5)
    stop(s7)
    ubus("resync", {"mac": m2_17})
    time.sleep(1.5)
    check(slave_entry(m2_17).get("ip") == "127.0.0.12",
          "old address alive: the claim is dropped: %s" % slave_entry(m2_17).get("ip"))
    ubus("forget", {"mac": m2_17})


def force_upgrade_test(s2):
    """17b. An upgrade waiting for event 33 blocks the next one; force
    drops it (its slave's info.upgrade says superseded) and starts the new."""
    img = os.path.join(WORK, "fw.bin")
    payload = open(img, "rb").read()
    z4 = ZscpSlave(Z4_IP, Z4_MAC)
    s4 = SlaveServer(Z4_IP, z4, Z4_MAC)
    s4.start()
    register(Z4_IP, Z4_MAC, Z4_MAC17, SLAVE_HANDLED)
    s4.wait(4)
    rc, out, evs = call(s2, "upgrade", Z2_MAC17, {"path": img, "confirm": "upgrade"})
    seq_a = out.get("seq")
    url_a = jbody(evs[0]).get("Parameter", {}).get("UpgURL", "") if evs else ""
    check(rc == 0 and out.get("state") == "started" and seq_a and url_a,
          "forced upgrade test: Z2 upgrade started")
    n0 = len(s4.events)
    rc, out, _ = ubus("upgrade", {"mac": Z4_MAC17, "path": img, "confirm": "upgrade"})
    time.sleep(0.5)
    check(rc != 0 and "force" in (out or {}).get("error", "") and len(s4.events) == n0,
          "second upgrade refused while one waits, the error names force")
    rc, out, _ = ubus("upgrade", {"mac": Z4_MAC17, "path": img, "confirm": "upgrade",
                                  "force": "yes"})
    check(rc != 0 and len(s4.events) == n0, "force must be a boolean")
    rc, out, _ = ubus("upgrade", {"mac": Z4_MAC17, "path": "/nonexistent", "confirm": "upgrade",
                                  "force": True})
    rc2, info, _ = ubus("info", {"mac": Z2_MAC17})
    u = (info or {}).get("upgrade", {})
    rc3, st, _ = ubus("status")
    check(rc != 0 and len(s4.events) == n0 and u.get("state") == "started" and
          u.get("seq") == seq_a and (st or {}).get("upgrade_serving"),
          "force with a missing image: refused, the waiting upgrade and its server stay")
    if FAIL_BIND:
        open(FAIL_BIND, "w").close()
        rc, out, _ = ubus("upgrade", {"mac": Z4_MAC17, "path": img, "confirm": "upgrade",
                                      "force": True})
        os.unlink(FAIL_BIND)
        time.sleep(0.5)
        rc2, info, _ = ubus("info", {"mac": Z2_MAC17})
        u = (info or {}).get("upgrade", {})
        rc3, st, _ = ubus("status")
        check(rc != 0 and "image server" in (out or {}).get("error", "") and
              len(s4.events) == n0, "force while the image server cannot start: refused, "
              "nothing sent to Z4: %s" % out)
        check(u.get("state") == "failed" and u.get("seq") == seq_a and
              u.get("error") == "image server replaced" and
              (st or {}).get("upgrade_serving") is False,
              "the waiting Z2 upgrade failed at once (image server replaced), no server: %s" % u)
        try:
            old = http_get(Z2_IP, url_a.split(":23080")[1]) if ":23080" in url_a else b"x"
        except OSError:
            old = b""       # connection refused: nothing listens any more
        check(old == b"", "old image URL no longer served (port closed): %r" % old[:40])
        # nor without its bind to listen_device: it would listen everywhere
        open(FAIL_BIND + ".dev", "w").close()
        rc, out, _ = ubus("upgrade", {"mac": Z4_MAC17, "path": img, "confirm": "upgrade"})
        os.unlink(FAIL_BIND + ".dev")
        rc3, st, _ = ubus("status")
        check(rc != 0 and "image server" in (out or {}).get("error", "") and
              len(s4.events) == n0 and (st or {}).get("upgrade_serving") is False,
              "image server not bound to listen_device: refused, no server: %s" % out)
        # nothing waits now: Z2 starts again without force, the flow below goes on
        rc, out, evs = call(s2, "upgrade", Z2_MAC17, {"path": img, "confirm": "upgrade"})
        seq_a = out.get("seq")
        url_a = jbody(evs[0]).get("Parameter", {}).get("UpgURL", "") if evs else ""
        check(rc == 0 and out.get("state") == "started" and seq_a and url_a,
              "after the failed force, a new upgrade starts without force")
    else:
        print("skip  force with a failing image server: no fail_bind.so preload (qemu or not built)")
    rc, out, evs = call(s4, "upgrade", Z4_MAC17, {"path": img, "confirm": "upgrade",
                                                  "force": True})
    seq_b = out.get("seq")
    P = jbody(evs[0]).get("Parameter", {}) if evs else {}
    url_b = P.get("UpgURL", "")
    check(rc == 0 and out.get("state") == "started" and seq_b and seq_b != seq_a and
          P.get("CmdType") == "SET_SFU_UPGRADE" and P.get("SequenceId") == seq_b,
          "force: Z4 upgrade started (seq %s, old %s)" % (seq_b, seq_a))
    rc, info, _ = ubus("info", {"mac": Z2_MAC17})
    u = (info or {}).get("upgrade", {})
    check(u.get("state") == "superseded" and u.get("seq") == seq_a and "forced" in u.get("error", ""),
          "Z2 info.upgrade: superseded, seq %s" % seq_a)
    try:
        old = http_get(Z2_IP, url_a.split(":23080")[1]) if ":23080" in url_a else b"x"
    except ConnectionResetError:
        old = b""
    # Z2 is no longer the allowed address: closed unanswered
    check(old == b"", "old image URL no longer served: %r" % old[:40])
    new = http_get(Z4_IP, url_b.split(":23080")[1]) if ":23080" in url_b else b""
    body = new.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in new else b""
    check(body == payload, "Z4 downloads the image from the new URL")
    # a late event 33 for the dropped upgrade does not touch Z4's
    send_event(33, json.dumps({"Result": "0", "return_Parameter": {
        "Status": "0", "CmdType": "SET_SFU_UPGRADE", "SequenceId": seq_a}}).encode(),
        Z2_IP, Z2_MAC)
    send_event(33, json.dumps({"Result": "0", "return_Parameter": {
        "Status": "0", "CmdType": "SET_SFU_UPGRADE", "Message": "ok",
        "SequenceId": seq_b}}).encode(), Z4_IP, Z4_MAC)
    time.sleep(0.5)
    rc, info, _ = ubus("info", {"mac": Z4_MAC17})
    u = (info or {}).get("upgrade", {})
    check(u.get("state") == "done" and u.get("seq") == seq_b, "Z4 upgrade done by its event 33")
    rc, info, _ = ubus("info", {"mac": Z2_MAC17})
    check((info or {}).get("upgrade", {}).get("state") == "report",
          "late event 33 of the dropped upgrade is kept only as a report")
    rc, _, _ = ubus("forget", {"mac": Z4_MAC17})


def stall_test():
    """19. A SET whose MF frame is still queued when it times out is dropped
    from the queue (never sent late) and falls back to ZSCP."""
    z3 = ZscpSlave(Z3_IP, Z3_MAC)
    s3 = SlaveServer(Z3_IP, z3, Z3_MAC, backlog=0)
    s3.start()
    register(Z3_IP, Z3_MAC, Z3_MAC17, SLAVE_HANDLED)
    s3.wait(4)
    time.sleep(1)
    # Stop accepting and fill the accept queue: the daemon's connects hang
    # (SYNs dropped) until its 3 s connect timeout.
    s3.running.clear()
    d0 = socket.create_connection((Z3_IP, 23002), timeout=2)
    d0.close()              # the thread was in accept(): let it fail this one
    time.sleep(0.5)
    dummies = []
    for _ in range(3):
        d = socket.socket()
        d.setblocking(False)
        try:
            d.connect((Z3_IP, 23002))
        except (BlockingIOError, OSError):
            pass
        dummies.append(d)
    time.sleep(0.3)
    n0 = len(s3.events)
    res = {k: {} for k in "abc"}
    ths = [threading.Thread(target=ubus_async, args=a) for a in (
        ("sfu_info", {"mac": Z3_MAC17}, res["a"]),
        ("wifi", {"mac": Z3_MAC17}, res["b"]),
        ("set_wifi", {"mac": Z3_MAC17, "params": {"SSIDIndex": "1", "SSID": "stall"},
                      "confirm": "set"}, res["c"]))]
    for th in ths:
        th.start()
        time.sleep(0.2)
    time.sleep(6.5)         # the SET timed out (5 s) while still queued
    for d in dummies:
        d.close()
    s3.running.set()
    for th in ths:
        th.join(40)
    time.sleep(2)
    sent = [jbody(e).get("Parameter", {}).get("CmdType") for e in s3.events[n0:] if e[1] == 31]
    out = (res["c"].get("r") or (1, None, ""))[1] or {}
    check("SET_FU_WIFI_INFO" not in sent,
          "timed-out queued MF SET never sent late: MF sent %s" % sent)
    check(out.get("mf", {}).get("error") == "send failed" and out.get("via") == "zscp",
          "queued MF SET dropped at its timeout, then ZSCP: %s %s" % (out, res["c"]))


def reboot_tests():
    """23. After an accepted reboot the slave is offline and "rebooting"
    until it registers or talks again, also if it never went down (Z5, poll
    off in this config)."""
    status = ["0"]

    def mf(P):
        return {"Result": "0", "return_Parameter": {
            "Status": status[0], "CmdType": P.get("CmdType"),
            "SequenceId": P.get("SequenceId")}}

    s5 = SlaveServer(Z5_IP, ZscpSlave(Z5_IP, Z5_MAC), Z5_MAC, mf=mf)
    s5.start()
    register(Z5_IP, Z5_MAC, Z5_MAC17, SLAVE_HANDLED)
    s5.wait(4)
    time.sleep(0.5)

    def state():
        e = slave_entry(Z5_MAC17)
        return e.get("online"), e.get("rebooting")

    def reboot():
        rc, out, _ = ubus("reboot", {"mac": Z5_MAC17, "confirm": "reboot"})
        return rc == 0 and out.get("ok")

    def sta():
        post_json({"rpcMethod": "Post", "parameter": {
            "CmdType": "ROOMPON_SLAVE_REPORT_STA_INFO", "MAC": "a1a2a3a4a5c1",
            "Ifoffline": "false", "ParentMac": Z5_MAC, "Interface": "wlan0"}}, ip=Z5_IP)

    check(state() == (True, False), "Z5 online before the reboot")
    status[0] = "-1"
    check(not reboot() and state() == (True, False), "reboot refused by the slave: still online")
    status[0] = "0"
    check(reboot() and state() == (False, True), "reboot accepted: offline, rebooting")
    ubus("wanled", {"mac": Z5_MAC17, "state": True})
    sta()
    time.sleep(1)
    check(state() == (False, True), "a send and a frame while it goes down: still rebooting")
    register(Z5_IP, Z5_MAC, Z5_MAC17, SLAVE_HANDLED)
    check(state() == (True, False), "registered again: online")
    time.sleep(1)

    check(reboot() and state() == (False, True), "second reboot: rebooting")
    time.sleep(16)
    check(state() == (False, True), "16 s without a frame: still rebooting")
    sta()
    check(state() == (True, False), "a frame after the first 15 s: online")

    # it answers "0" but stays up and says nothing
    check(reboot(), "third reboot accepted")
    n0, t0 = len(s5.events), time.time()
    while state() != (True, False) and time.time() - t0 < 140:
        time.sleep(1)
    dt = time.time() - t0
    sent = [e[1] for e in s5.events[n0:]]       # 17: force_channel zscp is left from above
    check(state() == (True, False) and sent == [17] and 115 <= dt <= 130,
          "never went down, poll off: asked once and online again after %.0f s: %s" % (dt, sent))
    ubus("forget", {"mac": Z5_MAC17})


def wan_cap_tests(restart_with, srv):
    # 19. list master_cap: 44 (ZSCP perf) advertised only when listed
    restart_with("".join("\tlist master_cap '%d'\n" % i for i in MASTER_CAP[:-1] + [44, 46]))
    t, r = post_json(cap_msg(SLAVE_MAC17, SLAVE_HANDLED + [44]), compress="stock")
    mc = r.get("parameter", {}).get("MasterCapInStr", [])
    check("44/ID_FTTR_ZSCP_PERF_DATA_SLAVE_AND_MASTER" in mc and len(mc) == len(MASTER_CAP) + 1
          and mc[-1] == "46/ID_FTTR_CUSTOMIZE_END",
          "list master_cap with 44: perf advertised, %d entries, end marker last" % len(mc))

    # 19b. perf: event 44 request (BE32 field), answer kept per field
    n0 = len(srv.events)
    post_json(br0_msg(SLAVE_IP, SLAVE_MAC))
    srv.wait(n0 + 4)
    rc, out, evs = call(srv, "perf", SLAVE_MAC17, {"field": 19})
    check(evs and evs[0][1] == 44 and evs[0][2] == struct.pack(">I", 19),
          "perf request: event 44, body BE32 field 19")
    check(rc == 0 and out.get("ok") and out.get("response", {}).get("field") == 19 and
          out["response"].get("gpb_hex") == "0a03616263", "perf answer returned as hex")
    rc, info, _ = ubus("info", {"mac": SLAVE_MAC17})
    check(info.get("perf", {}).get("19", {}).get("len") == 5, "perf sample kept in info.perf")
    srv.perf = False
    rc, out, _ = call(srv, "perf", SLAVE_MAC17, {"field": 1})
    check(rc == 0 and out.get("ok") is False and
          "6 7 9 18 19 20 23 24 33" in out.get("error", "") and
          "master_cap" in out.get("error", ""),
          "perf timeout names the fields a G1615 answers: %s" % out.get("error"))
    srv.perf = True
    ubus("forget", {"mac": SLAVE_MAC17})

    # 20. WAN LED: on at registration, never off, no netifd needed
    restart_with("")
    n0 = len(srv.events)
    register(SLAVE_IP, SLAVE_MAC, SLAVE_MAC17, SLAVE_HANDLED)
    srv.wait(n0 + 4)
    time.sleep(0.5)
    led = [e[2] for e in srv.events[n0:] if e[1] == 5]
    check(led == [LED_ON], "WAN LED on at registration without any netifd: %s" %
          [x.hex() for x in led])
    n0 = len(srv.events)
    time.sleep(12)          # longer than the old 10 s WAN poll
    check(not [e for e in srv.events[n0:] if e[1] == 5],
          "no further event 5 while the slave stays registered")

    # 21. a BR0 report inside the 10 s push window is pushed when the window
    # ends, not dropped (G1615 reports again once its LAN route is back and
    # its LED stays off until pushed); more reports meanwhile add nothing
    n0 = len(srv.events)
    post_json(br0_msg(SLAVE_IP, SLAVE_MAC))
    srv.wait(n0 + 4, tmo=4)
    t0 = time.time()
    check([e[1] for e in srv.events[n0:]] == [11, 5, 13, 14],
          "BR0 after the window: pushes at once: %s" % [e[1] for e in srv.events[n0:]])
    time.sleep(4)
    n1 = len(srv.events)
    post_json(br0_msg(SLAVE_IP, SLAVE_MAC))
    time.sleep(1)
    post_json(br0_msg(SLAVE_IP, SLAVE_MAC))
    time.sleep(0.5)
    check(not [e for e in srv.events[n1:] if e[1] == 5],
          "BR0 inside the window: no push right away")
    body = srv.wait_ev(5, n1, tmo=10)
    dt = time.time() - t0
    check(body == LED_ON and 8.5 <= dt <= 12,
          "BR0 inside the window: LED on pushed when it ends (%.1f s after the last push)" % dt)
    time.sleep(2.5)
    led = [e for e in srv.events[n1:] if e[1] == 5]
    check(len(led) == 1 and [e[1] for e in srv.events[n1:]] == [11, 5, 13, 14],
          "two reports in the window: one deferred push: %s" % [e[1] for e in srv.events[n1:]])


try:
    main()
finally:
    for p in reversed(procs):
        p.terminate()
        try:
            p.wait(3)
        except Exception:
            p.kill()
    off = [(sv.mac, e[2].hex()) for sv in SERVERS for e in sv.events
           if e[1] == 5 and e[2] not in (LED_ON, bytes.fromhex("00000001"))]
    check(SERVERS and not off, "event 5 only ever LED on (bar the raw push test): %s" % off)
    log = os.path.join(WORK, "zmeshd.log")
    if os.path.exists(log):
        text = open(log).read()
        check(FAKE_PSK in text and FAKE_VRDAT in text and "registered again" in text,
              "log shows frames as they are (PSK, VrDat) and the re-registration")
print("%d failure(s)" % fails)
sys.exit(1 if fails else 0)
