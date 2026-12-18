#include "CustomerAuthController.h"

#include <drogon/HttpClient.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>

using namespace drogon;

namespace {
using Callback = std::function<void(const HttpResponsePtr&)>;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Database openSessionDatabase() {
    for (const char* path : {"../data/snackshop.db", "data/snackshop.db"}) {
        sqlite3* raw = nullptr;
        const int rc = sqlite3_open_v2(path, &raw, SQLITE_OPEN_READWRITE, nullptr);
        Database db(raw, sqlite3_close);
        if (rc == SQLITE_OK) {
            sqlite3_busy_timeout(db.get(), 2000);
            return db;
        }
    }
    return Database(nullptr, sqlite3_close);
}

Statement prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    return Statement(raw, sqlite3_finalize);
}

HttpResponsePtr response(HttpStatusCode status, const char* message,
                         Json::Value data = Json::objectValue) {
    Json::Value body;
    body["code"] = status == k200OK ? 0 : 1;
    body["message"] = message;
    body["data"] = std::move(data);
    auto resp = HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(status);
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}

std::string hex(const unsigned char* bytes, size_t length) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(length * 2);
    for (size_t i = 0; i < length; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}

std::string hashToken(const std::string& token) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(token.data()), token.size(), digest);
    return hex(digest, sizeof digest);
}

bool validIdentifier(const std::string& value, size_t maxLength) {
    return !value.empty() && value.size() <= maxLength &&
        std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
}

void issueSession(const std::string& appId, const std::string& openId, const Callback& callback) {
    std::array<unsigned char, 32> bytes{};
    if (RAND_bytes(bytes.data(), bytes.size()) != 1) {
        callback(response(k500InternalServerError, "could not create login session"));
        return;
    }
    const std::string token = "cs_" + hex(bytes.data(), bytes.size());
    const std::string hash = hashToken(token);
    auto db = openSessionDatabase();
    if (!db) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return;
    }
    auto account = prepare(db.get(),
        "INSERT INTO customer_accounts (id, wechat_app_id, wechat_open_id) "
        "VALUES ('wechat:' || lower(hex(randomblob(32))), ?, ?) "
        "ON CONFLICT (wechat_app_id, wechat_open_id) DO NOTHING;");
    if (!account) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return;
    }
    sqlite3_bind_text(account.get(), 1, appId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(account.get(), 2, openId.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(account.get()) != SQLITE_DONE) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return;
    }
    auto stmt = prepare(db.get(),
        "INSERT INTO customer_sessions (token_hash, customer_id, expires_at) "
        "SELECT ?, id, CAST(strftime('%s', 'now', '+7 days') AS INTEGER) "
        "FROM customer_accounts WHERE wechat_app_id = ? AND wechat_open_id = ?;");
    if (!stmt) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return;
    }
    sqlite3_bind_text(stmt.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 2, appId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 3, openId.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE || sqlite3_changes(db.get()) != 1) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return;
    }
    sqlite3_exec(db.get(),
        "DELETE FROM customer_sessions WHERE expires_at <= CAST(strftime('%s','now') AS INTEGER);",
        nullptr, nullptr, nullptr);
    Json::Value data;
    data["token"] = token;
    callback(response(k200OK, "success", std::move(data)));
}
}  // namespace

void CustomerAuthController::login(const HttpRequestPtr& req, Callback&& callback) {
    const auto json = req->getJsonObject();
    if (!json || !json->isObject() || !(*json)["code"].isString() ||
        !validIdentifier((*json)["code"].asString(), 256)) {
        callback(response(k400BadRequest, "WeChat login code is required"));
        return;
    }
    const char* app = std::getenv("SNACKSHOP_WECHAT_APP_ID");
    const char* secret = std::getenv("SNACKSHOP_WECHAT_APP_SECRET");
    if (!app || !validIdentifier(app, 64) || !secret || !*secret) {
        callback(response(k503ServiceUnavailable, "WeChat login is not configured"));
        return;
    }
    // The test suite substitutes a loopback provider only in its disposable build.
#ifdef SNACKSHOP_TEST_WECHAT_ORIGIN
    auto client = HttpClient::newHttpClient(SNACKSHOP_TEST_WECHAT_ORIGIN);
#else
    auto client = HttpClient::newHttpClient("https://api.weixin.qq.com");
#endif
    auto exchange = HttpRequest::newHttpRequest();
    exchange->setMethod(Get);
    exchange->setPath("/sns/jscode2session");
    exchange->setParameter("appid", app);
    exchange->setParameter("secret", secret);
    exchange->setParameter("js_code", (*json)["code"].asString());
    exchange->setParameter("grant_type", "authorization_code");
    client->sendRequest(exchange,
        [client, appId = std::string(app), done = std::move(callback)](
            ReqResult result, const HttpResponsePtr& reply) {
            if (result != ReqResult::Ok || !reply || reply->statusCode() != k200OK) {
                done(response(k502BadGateway, "WeChat login unavailable"));
                return;
            }
            Json::Value wechat;
            Json::CharReaderBuilder builder;
            std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
            const auto body = reply->body();
            if (body.empty() || !reader->parse(body.data(), body.data() + body.size(), &wechat, nullptr) ||
                !wechat.isObject()) {
                done(response(k502BadGateway, "invalid WeChat login response"));
                return;
            }
            if (wechat.isMember("errcode") &&
                (!wechat["errcode"].isInt() || wechat["errcode"].asInt() != 0)) {
                done(response(k401Unauthorized, "WeChat login failed"));
                return;
            }
            if (!wechat["openid"].isString() || !validIdentifier(wechat["openid"].asString(), 128)) {
                done(response(k502BadGateway, "invalid WeChat login response"));
                return;
            }
            issueSession(appId, wechat["openid"].asString(), done);
        }, 5.0);
}

std::string requireCustomerId(const HttpRequestPtr& req, const Callback& callback) {
    const auto auth = req->getHeader("Authorization");
    constexpr char prefix[] = "Bearer cs_";
    constexpr size_t prefixLength = sizeof prefix - 1;
    if (auth.size() != prefixLength + 64 || auth.compare(0, prefixLength, prefix) != 0) {
        callback(response(k401Unauthorized, "customer login required"));
        return {};
    }
    auto db = openSessionDatabase();
    if (!db) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return {};
    }
    auto stmt = prepare(db.get(),
        "SELECT customer_id FROM customer_sessions "
        "WHERE token_hash = ? AND expires_at > CAST(strftime('%s','now') AS INTEGER);");
    if (!stmt) {
        callback(response(k503ServiceUnavailable, "customer login unavailable"));
        return {};
    }
    const auto hash = hashToken(auth.substr(7));
    sqlite3_bind_text(stmt.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_ROW) {
        return reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 0));
    }
    callback(rc == SQLITE_DONE
        ? response(k401Unauthorized, "customer login required")
        : response(k503ServiceUnavailable, "customer login unavailable"));
    return {};
}
