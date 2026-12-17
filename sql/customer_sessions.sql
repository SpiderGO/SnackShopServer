CREATE TABLE IF NOT EXISTS customer_accounts (
    id TEXT PRIMARY KEY NOT NULL,
    wechat_app_id TEXT NOT NULL,
    wechat_open_id TEXT NOT NULL,
    UNIQUE (wechat_app_id, wechat_open_id)
);

CREATE TABLE IF NOT EXISTS customer_sessions (
    token_hash TEXT PRIMARY KEY NOT NULL,
    customer_id TEXT NOT NULL,
    expires_at INTEGER NOT NULL,
    FOREIGN KEY (customer_id) REFERENCES customer_accounts (id)
);

CREATE INDEX IF NOT EXISTS idx_customer_sessions_expires
    ON customer_sessions (expires_at);
CREATE INDEX IF NOT EXISTS idx_orders_customer_id
    ON orders (customer_id, id);
