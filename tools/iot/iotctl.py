"""Local campus integration client. Only the service operator sees the ticket QR."""
import argparse
import csv
from datetime import datetime, timezone
import json
import os
import re
import sys
import time
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import Request, HTTPRedirectHandler, build_opener

FIELDS = "request_id,lock,action,user_id,kind,uid,index,valid_to".split(",")


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None  # never forward server credentials


def api(operator=False):
    base = os.getenv("SL_URL", "").rstrip("/")
    uri = urlsplit(base)
    local = uri.hostname in ("localhost", "127.0.0.1", "::1")
    if not uri.hostname or uri.username is not None or uri.path or uri.query or uri.fragment or (
            uri.scheme != "https" and not (uri.scheme == "http" and local)):
        raise ValueError("请设置 SL_URL 为学校 HTTPS 地址，本地联调可使用 http://127.0.0.1:8080")
    name = "SL_OPS_TOKEN" if operator else "SL_IOT_TOKEN"
    token = os.environ.get(name, "")
    if len(token) < 32:
        raise ValueError("缺少 " + name)
    client = build_opener(NoRedirect)

    def call(method, path, body=None, key=None):
        headers = {"Authorization": "Bearer " + token, "Content-Type": "application/json"}
        if key:
            headers["Idempotency-Key"] = key
        payload = None if body is None else json.dumps(body).encode()
        request = Request(base + "/iot/v1/" + path, payload, headers, method=method)
        with client.open(request, timeout=10) as response:
            return json.load(response) if response.status != 204 else {}
    return call


def require(ok, message):
    if not ok:
        raise ValueError(message)


def eui(value):
    require(re.fullmatch("[0-9a-f]{16}", value), "锁号须为 16 位小写十六进制")
    return value


def number(value, low, high):
    require(re.fullmatch("[0-9]+", value) and low <= int(value) <= high, "编号或索引超出范围")
    return int(value)


def expiry(value):
    require(re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(Z|[+-]\d\d:\d\d)", value), "请使用带时区的 RFC3339 时间")
    dt = datetime.fromisoformat(value.replace("Z", "+00:00"))
    require(datetime.now(timezone.utc) < dt and dt.timestamp() <= 0xffffffff, "过期时间无效")
    return value


def parse(file):
    reader = csv.DictReader(file, strict=True)
    require(reader.fieldnames == FIELDS, "CSV 表头应为 " + ",".join(FIELDS))
    seen = set()
    rows = []
    for row in reader:
        try:
            require(None not in row and None not in row.values(), "列数不正确")
            key = row["request_id"]
            require(re.fullmatch("[a-zA-Z0-9_.-]{1,96}", key) and key not in seen, "请求号无效或重复")
            seen.add(key)
            body = {"action": row["action"], "user_id": number(row["user_id"], 1, 0xffffffff)}
            kind = row["kind"]
            if body["action"] == "grant":
                body.update(kind=kind, valid_to=expiry(row["valid_to"]))
                if kind == "card":
                    require(not row["index"] and re.fullmatch(r"(?:[0-9a-fA-F]{2}){4,10}", row["uid"])
                            and len(row["uid"]) in (8, 14, 20), "卡 UID 须为 4/7/10 字节十六进制")
                    body["uid"] = row["uid"]
                elif kind == "phone":  # a student; other roles are set on the operator page
                    require(not row["uid"] and not row["index"], "手机授权不填 UID 和索引")
                else:
                    require(kind in ("fingerprint", "face") and not row["uid"], "凭证类型或索引无效")
                    body["index"] = number(row["index"], 0, 65535)
            else:
                require(body["action"] in ("revoke_user", "revoke_phone") and
                        not any(row[k] for k in FIELDS[4:]), "撤销只填写请求号、锁号、操作和用户")
            rows.append((key, eui(row["lock"]), body))
        except ValueError as exc:
            raise ValueError(f"第 {reader.line_num} 行 {exc}") from None
    require(rows, "名单为空")
    return rows


def run_batch(rows, call, wait):
    """Hands every row to the platform, then reports what the locks confirmed.

    The platform stores the changes, keeps their order for each lock and
    repeats them while a lock is out of reach. Running the same file again
    with the same request ids changes nothing and continues the report.
    """
    jobs = {}
    failed = False

    def report(key, status, job=None, **more):
        nonlocal failed
        failed = failed or status not in ("ok", "session_revoked")
        print(json.dumps(dict(request_id=key, job_id=job, status=status, **more)), flush=True)

    unresolved = set()
    for key, lock, body in rows:
        prefix = f"locks/{lock}/"
        try:
            if lock in unresolved:  # an earlier row may be missing: keep the order
                report(key, "skipped")
            elif body["action"] == "revoke_phone":
                call("DELETE", prefix + f"users/{body['user_id']}/phone")
                report(key, "session_revoked")
            else:
                jobs[key] = int(call("POST", prefix + "credentials", body, key)["job_id"])
        except HTTPError as exc:
            report(key, f"http_{exc.code}")
            unresolved.add(lock)
        except (OSError, ValueError, TypeError, KeyError):
            report(key, "uncertain")
            unresolved.add(lock)
    end = time.monotonic() + wait
    while jobs:
        for key, job in list(jobs.items()):
            try:
                state = call("GET", f"jobs/{job}")
            except (OSError, ValueError):
                continue  # asked again below
            if state.get("done"):
                del jobs[key]
                results = [i.get("lock_result") or i["state"] for i in state.get("items", [])]
                report(key, "ok" if state.get("ok") else "check_result", job, **({"result": results} if results else {}))
        if time.monotonic() >= end:
            break
        if jobs:
            time.sleep(0.5)
    for key, job in jobs.items():
        report(key, "pending", job)  # still stored on the platform, and delivered later
    return int(failed)


def ticket(args):
    import qrcode
    require(sys.stdout.isatty(), "请在现场终端显示授权码，勿重定向至日志")
    resident = args.action == "open"
    body = {"user_id": number(args.user, 1, 0xffffffff)}
    if resident:
        body["valid_to"] = expiry(args.until)
    else:
        require(not args.until, "维修工单由服务端限定有效期")
        body["action"] = args.action
    if args.action == "replace":
        if args.spare:  # otherwise the technician may use any free board
            body["replacement"] = eui(args.spare)
            require(args.spare != args.lock, "新旧锁号相同")
        if args.dead:
            body.update(old_dead=True, reason=args.dead)
        body["keep_panel"] = args.keep_panel
    else:
        require(not (args.spare or args.dead or args.keep_panel), "仅更换主板可指定备件、故障原因和前面板")
    if args.action == "sync":
        require(args.grants, "补发需要 --grants 名单")
        with open(args.grants, encoding="utf-8-sig", newline="") as file:
            rows = parse(file)
        require(len(rows) <= 8 and all(lock == args.lock and grant["action"] == "grant"
                                        for _, lock, grant in rows), "补发仅允许同一把锁的 1 到 8 条 grant")
        body["grants"] = [grant for _, _, grant in rows]
    else:
        require(not args.grants, "仅补发可提供 --grants")
    path = "locks/" + eui(args.lock) + ("/tickets" if resident else "/work-orders")
    result = api(not resident)("POST", path, body)
    qr = qrcode.QRCode(border=4)
    qr.add_data(result["ticket"])
    qr.print_tty()
    print("扫码截止", result["redeem_by"])
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cmds = parser.add_subparsers(dest="command", required=True)
    one = cmds.add_parser("ticket")
    one.add_argument("action", choices=["open", "inspect", "activate", "replace", "unbind", "sync"])
    one.add_argument("lock")
    one.add_argument("user")
    one.add_argument("--until", default="")
    one.add_argument("--spare", default="")
    one.add_argument("--dead", default="", metavar="故障原因", help="旧主板已损坏，无法应答")
    one.add_argument("--keep-panel", action="store_true", help="前面板沿用旧的，指纹和人脸不用重录")
    one.add_argument("--grants", default="")
    batch = cmds.add_parser("batch")
    batch.add_argument("csv")
    batch.add_argument("--apply", action="store_true")
    batch.add_argument("--wait", type=int, default=15)
    args = parser.parse_args()
    if args.command == "ticket":
        return ticket(args)
    require(0 < args.wait <= 3600, "等待秒数范围 1–3600")
    with open(args.csv, encoding="utf-8-sig", newline="") as file:
        rows = parse(file)
    if not args.apply:
        print(f"{len(rows)} 行格式校验通过，未下发。指定 --apply 才会执行。")
        return 0
    return run_batch(rows, api(), args.wait)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError, ImportError, csv.Error, KeyError) as exc:
        sys.exit(str(exc))
