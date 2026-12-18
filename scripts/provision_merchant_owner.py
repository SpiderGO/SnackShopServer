"""Create or reset a store owner using an interactive password prompt."""

import argparse
import getpass
import hashlib
import re
import secrets
import sqlite3
from pathlib import Path


def password_hash(password):
    salt = secrets.token_hex(16)
    key = hashlib.pbkdf2_hmac("sha256", password.encode(), salt.encode(), 600_000)
    return f"pbkdf2-sha256$600000${salt}${key.hex()}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("database", type=Path)
    parser.add_argument("username")
    parser.add_argument("--reset", action="store_true", help="Reset an existing owner's password")
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,48}", args.username):
        parser.error("Invalid username")
    password = getpass.getpass("Owner password: ")
    if len(password) < 12 or len(password.encode()) > 256:
        parser.error("Password must be at least 12 characters and at most 256 UTF-8 bytes")
    if password != getpass.getpass("Confirm password: "):
        parser.error("Passwords do not match")

    database = args.database.resolve(strict=True)
    with sqlite3.connect(database.as_uri() + "?mode=rw", uri=True) as db:
        if not db.execute("SELECT 1 FROM sqlite_master WHERE type='trigger' "
                          "AND name='revoke_merchant_sessions_after_account_change'").fetchone():
            parser.error("Apply sql/merchant_access.sql before provisioning an owner")
        if args.reset:
            result = db.execute("UPDATE merchant_users SET password=?, enabled=1 "
                                "WHERE username=? AND role='owner'", (password_hash(password), args.username))
        else:
            result = db.execute("INSERT INTO merchant_users(username,password,role,enabled) "
                                "VALUES (?,?,'owner',1) ON CONFLICT(username) DO NOTHING",
                                (args.username, password_hash(password)))
        if result.rowcount != 1:
            parser.error("Owner action failed. Check the username and --reset option")
    print("Owner account ready")


if __name__ == "__main__":
    main()
