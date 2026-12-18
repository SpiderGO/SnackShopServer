CREATE TABLE IF NOT EXISTS order_submissions (
    customer_id TEXT NOT NULL,
    request_id TEXT NOT NULL,
    payload_hash TEXT NOT NULL,
    order_id INTEGER NOT NULL UNIQUE REFERENCES orders(id),
    PRIMARY KEY (customer_id, request_id)
);
