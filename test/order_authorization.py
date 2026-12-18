"""Exercise the HTTP authorization contract in an isolated WSL build."""

import json
import os
import socket
import sqlite3
import subprocess
import tempfile
import threading
import time
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import parse_qs, urlsplit
from urllib.request import ProxyHandler, Request, build_opener

ROOT = Path(__file__).resolve().parents[1]
OPENER = build_opener(ProxyHandler({}))
sys.path.insert(0, str(ROOT / "scripts"))
from provision_merchant_owner import password_hash


class WeChatFixture(BaseHTTPRequestHandler):
    codes = {"first-a": "account-a", "second-a": "account-a", "first-b": "account-b"}

    def do_GET(self):
        target = urlsplit(self.path)
        query = parse_qs(target.query)
        assert target.path == "/sns/jscode2session"
        assert query["appid"] == ["fixture-app"]
        assert query["secret"] == ["fixture-secret"]
        assert query["grant_type"] == ["authorization_code"]
        identity = self.codes.pop(query["js_code"][0], None)
        self.send_response(200)
        # The provider may send JSON as text/plain.
        self.send_header("Content-Type", "text/plain")
        self.end_headers()
        payload = {"openid": identity, "session_key": "fixture-only"} if identity else {"errcode": 40029}
        self.wfile.write(json.dumps(payload).encode())

    def log_message(self, *_):
        pass


def http(base, path, method="GET", data=None, token=None, expected=200):
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = "Bearer " + token
    request = Request(base + path, json.dumps(data).encode() if data is not None else None,
                      headers, method=method)
    try:
        response = OPENER.open(request, timeout=5)
    except HTTPError as error:
        response = error
    with response:
        raw = response.read()
        assert response.status == expected, (method, path, response.status, expected, raw)
        if path == "/ping":
            return raw
        payload = json.loads(raw)
        assert (payload["code"] == 0) == (expected == 200), payload
        return payload["data"]


def verify(base, database):
    def call(*args, **kwargs):
        return http(base, *args, **kwargs)

    def login(code):
        result = call("/api/customer/login", "POST", {"code": code})
        assert set(result) == {"token"}
        return result["token"]

    a, b = login("first-a"), login("first-b")
    call("/api/customer/login", "POST", {"code": "first-b"}, expected=401)
    call("/api/customer/login", "POST", [], expected=400)
    call("/api/merchant/login", "POST", {"username": "merchant", "password": "123456"}, expected=401)
    call("/api/merchant/orders", token="legacy-session", expected=401)
    owner = call("/api/merchant/login", "POST",
                 {"username": "fixture-owner", "password": "fixture-owner-password"})
    assert owner["role"] == "owner"
    merchant = owner["token"]
    order = {"customerName": "Synthetic customer", "customerPhone": "13800000000",
             "customerId": "ignored-legacy-id", "items": [{"variantId": 1, "quantity": 1}]}
    with sqlite3.connect(database) as db:
        legacy = db.execute("INSERT INTO orders (customer_id, total_amount) VALUES (?, 1)",
                            ("wechat:fixture-app:account-a",)).lastrowid

    def stock():
        return call("/api/products")[0]["variants"][0]["stock"]

    original = stock()
    call("/api/orders", "POST", order, expected=401)
    call("/api/orders", token=merchant, expected=401)
    call("/api/merchant/orders", token=a, expected=401)
    order_id = call("/api/orders", "POST", order, token=a)["id"]
    cancel = f"/api/orders/{order_id}/cancel"
    assert stock() == original - 1
    assert [row["id"] for row in call("/api/orders", token=a)] == [order_id]
    assert call("/api/orders?customerId=ignored-legacy-id", token=b) == []
    call(cancel, "PATCH", {"customerId": "ignored-legacy-id"}, token=b, expected=404)
    call(f"/api/orders/{legacy}/cancel", "PATCH", token=a, expected=404)
    call(cancel, "PATCH", expected=401)
    assert stock() == original - 1
    assert call("/api/orders", token=a)[0]["status"] == "待商家确认"

    renewed = login("second-a")
    assert renewed != a
    assert call("/api/orders", token=renewed)[0]["id"] == order_id
    call(cancel, "PATCH", token=renewed)
    call(cancel, "PATCH", token=renewed, expected=400)
    assert stock() == original
    assert call("/api/orders", token=renewed)[0]["status"] == "已取消"

    accepted = call("/api/orders", "POST", order, token=a)["id"]
    call(f"/api/orders/{accepted}/status", "PATCH", {"status": "已接单"}, token=merchant)
    call(f"/api/orders/{accepted}/cancel", "PATCH", token=a, expected=400)
    assert stock() == original - 1
    assert len(call("/api/merchant/orders", token=merchant)) == 3
    verify_staff(call, merchant, a, order, database)

    with sqlite3.connect(database) as db:
        assert db.execute("SELECT COUNT(*) FROM customer_sessions WHERE token_hash = ?", (a,)).fetchone()[0] == 0
        db.execute("UPDATE customer_sessions SET expires_at = 0")
    call("/api/orders", token=a, expected=401)
    print("PASS: login, two-account order isolation, re-login, cancellation and stock, merchant separation, session expiry")


def verify_staff(call, owner, customer, order, database):
    staff_path = "/api/merchant/staff"
    credentials = {"username": "fixture-clerk", "password": "fixture-clerk-password"}
    staff_id = call(staff_path, "POST", dict(credentials, role="owner"), token=owner)["id"]
    call(staff_path, "POST", credentials, token=owner, expected=409)
    assert call(staff_path, token=owner) == [{"id": staff_id, "username": credentials["username"], "enabled": True}]
    account = call("/api/merchant/login", "POST", credentials)
    assert account["role"] == "clerk"
    clerk = account["token"]
    assert len(call("/api/merchant/orders", token=clerk)) == 3
    order_id = call("/api/orders", "POST", order, token=customer)["id"]
    call(staff_path, token=clerk, expected=403)
    call(staff_path, "POST", credentials, token=clerk, expected=403)
    call("/api/merchant/products", token=clerk, expected=403)
    call("/api/products/1/stock", "PATCH", {"stock": 29}, token=clerk, expected=403)
    call("/api/upload/product-image", "POST", token=clerk, expected=403)
    status = f"/api/orders/{order_id}/status"
    call(status, "PATCH", {"status": "已取消"}, token=clerk, expected=403)
    call(status, "PATCH", {"status": "已完成"}, token=clerk, expected=400)
    call(status, "PATCH", {"status": "已接单"}, token=clerk)
    call(status, "PATCH", {"status": "已完成"}, token=clerk)
    call(status, "PATCH", {"status": "已接单"}, token=clerk, expected=400)
    assert call("/api/products/1/stock", "PATCH", {"stock": 29}, token=owner)["stock"] == 29
    variant = {"variantName": "默认", "price": 6.5, "stock": 24}
    call("/api/product-variants/1", "PATCH", variant, token=clerk, expected=403)
    call("/api/product-variants/1", "PATCH", variant, token=owner)
    enabled_path = f"{staff_path}/{staff_id}/enabled"
    call(enabled_path, "PATCH", {"enabled": False}, token=clerk, expected=403)
    call(enabled_path, "PATCH", {"enabled": False}, token=owner)
    call("/api/merchant/orders", token=clerk, expected=401)
    call("/api/merchant/login", "POST", credentials, expected=401)
    call(enabled_path, "PATCH", {"enabled": True}, token=owner)
    call("/api/merchant/orders", token=clerk, expected=401)
    new_token = call("/api/merchant/login", "POST", credentials)["token"]
    call("/api/merchant/logout", "POST", token=new_token)
    call("/api/merchant/orders", token=new_token, expected=401)
    with sqlite3.connect(database) as db:
        assert db.execute("SELECT password FROM merchant_users WHERE id=?", (staff_id,)).fetchone()[0].startswith("pbkdf2-sha256$")
        assert db.execute("SELECT 1 FROM merchant_sessions WHERE token=?", (clerk,)).fetchone() is None
        assert db.execute("SELECT enabled,password FROM merchant_users WHERE username='merchant'").fetchone() == (0, "")
        audit = db.execute("SELECT merchant_id,action,target_id FROM merchant_audit").fetchall()
        assert (staff_id, "order.status", order_id) in audit
        assert any(row[0] != staff_id and row[1:] == ("product.stock", 1) for row in audit)
        assert any(row[0] != staff_id and row[1:] == ("variant.stock", 1) for row in audit)
        assert any(row[0] != staff_id and row[1:] == ("staff.disable", staff_id) for row in audit)
    print("PASS: merchant owner and clerk permissions, disabled sessions, audit and credential storage")


def main():
    with tempfile.TemporaryDirectory(prefix="snackshop-order-auth-") as tmp:
        directory = Path(tmp)
        data = directory / "data"
        data.mkdir()
        database = data / "snackshop.db"
        with sqlite3.connect(database) as db:
            for name in ("init", "product_variants", "orders", "merchant_users",
                         "merchant_sessions", "customer_sessions"):
                db.executescript((ROOT / "sql" / (name + ".sql")).read_text())
            db.execute("INSERT INTO merchant_users(username,password,role) VALUES ('merchant','123456','merchant')")
            db.execute("INSERT INTO merchant_sessions(merchant_id,token,expires_at) "
                       "VALUES (1,'legacy-session',datetime('now','+7 days'))")
            db.commit()
            db.executescript((ROOT / "sql" / "merchant_access.sql").read_text())
            db.execute("INSERT INTO merchant_users(username,password,role) VALUES (?,?,?)",
                       ("fixture-owner", password_hash("fixture-owner-password"), "owner"))
            db.execute("INSERT INTO product_variants (product_id, variant_name, price, stock) "
                       "VALUES (1, '默认', 6.5, 20)")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        with ThreadingHTTPServer(("127.0.0.1", 0), WeChatFixture) as provider:
            thread = threading.Thread(target=provider.serve_forever, daemon=True)
            thread.start()
            build = directory / "build"
            subprocess.run(["cmake", "-S", str(ROOT), "-B", str(build),
                            f"-DSNACKSHOP_TEST_WECHAT_ORIGIN=http://127.0.0.1:{provider.server_port}",
                            f"-DSNACKSHOP_TEST_HTTP_PORT={port}"], check=True)
            subprocess.run(["cmake", "--build", str(build), "--parallel", "4"], check=True)
            env = dict(os.environ, SNACKSHOP_WECHAT_APP_ID="fixture-app",
                       SNACKSHOP_WECHAT_APP_SECRET="fixture-secret")
            with subprocess.Popen([str(build / "SnackShopServer")], cwd=build, env=env) as service:
                try:
                    base = f"http://127.0.0.1:{port}"
                    for _ in range(50):
                        if service.poll() is not None:
                            raise RuntimeError("Test server exited")
                        try:
                            http(base, "/ping")
                            break
                        except URLError:
                            time.sleep(0.1)
                    else:
                        raise RuntimeError("Test server never started")
                    verify(base, database)
                finally:
                    if service.poll() is None:
                        service.terminate()
                        service.wait(timeout=10)
                    provider.shutdown()


if __name__ == "__main__":
    main()
