BEGIN IMMEDIATE;

-- Legacy credentials and sessions cannot be carried into the new login flow.
UPDATE merchant_users SET enabled = 0, password = ''
WHERE password NOT LIKE 'pbkdf2-sha256$600000$%' OR role NOT IN ('owner', 'clerk');
UPDATE merchant_sessions SET enabled = 0 WHERE token NOT LIKE 'sha256:%';

CREATE TABLE IF NOT EXISTS merchant_audit (
    id INTEGER PRIMARY KEY,
    merchant_id INTEGER NOT NULL REFERENCES merchant_users(id),
    action TEXT NOT NULL,
    target_id INTEGER NOT NULL,
    detail TEXT NOT NULL,
    created_at TEXT NOT NULL DEFAULT (datetime('now'))
);

CREATE TRIGGER IF NOT EXISTS revoke_merchant_sessions_after_account_change
AFTER UPDATE OF enabled, password, role ON merchant_users
WHEN NEW.enabled <> OLD.enabled OR NEW.password <> OLD.password OR NEW.role <> OLD.role
BEGIN
    UPDATE merchant_sessions SET enabled = 0 WHERE merchant_id = NEW.id AND enabled = 1;
END;

COMMIT;
