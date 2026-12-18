#include "MerchantAuthController.h"
#include "MerchantAccess.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <memory>

namespace {
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
constexpr int iterations = 600000;
const std::string passwordPrefix = "pbkdf2-sha256$600000$";

Database openDatabase() {
    for (const char* path : {"../data/snackshop.db", "data/snackshop.db"}) {
        sqlite3* handle = nullptr;
        const auto rc = sqlite3_open_v2(path, &handle, SQLITE_OPEN_READWRITE, nullptr);
        Database db(handle, sqlite3_close);
        if (rc == SQLITE_OK) {
            sqlite3_busy_timeout(db.get(), 1000);
            return db;
        }
    }
    return Database(nullptr, sqlite3_close);
}

Statement prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    return Statement(stmt, sqlite3_finalize);
}

void bindText(sqlite3_stmt* stmt, int n, const std::string& value) {
    sqlite3_bind_text(stmt, n, value.data(), value.size(), SQLITE_TRANSIENT);
}

std::string text(sqlite3_stmt* stmt, int column) {
    return reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
}

HttpResponsePtr response(HttpStatusCode status, const char* message,
                         Json::Value data = Json::objectValue) {
    Json::Value result;
    result["code"] = status == k200OK ? 0 : 1;
    result["message"] = message;
    result["data"] = std::move(data);
    auto reply = HttpResponse::newHttpJsonResponse(result);
    reply->setStatusCode(status);
    reply->addHeader("Cache-Control", "no-store");
    return reply;
}

bool execute(sqlite3* db, const char* sql) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

std::string hex(const unsigned char* bytes, size_t size) {
    const char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}

bool validUsername(const std::string& name) {
    return !name.empty() && name.size() <= 48 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

std::string passwordHash(const std::string& password, const std::string& salt) {
    std::array<unsigned char, 32> key{};
    if (PKCS5_PBKDF2_HMAC(password.data(), password.size(),
                          reinterpret_cast<const unsigned char*>(salt.data()), salt.size(),
                          iterations, EVP_sha256(), key.size(), key.data()) != 1) {
        return {};
    }
    return passwordPrefix + salt + "$" + hex(key.data(), key.size());
}

std::string newPasswordHash(const std::string& password) {
    std::array<unsigned char, 16> salt{};
    if (RAND_bytes(salt.data(), salt.size()) != 1) return {};
    return passwordHash(password, hex(salt.data(), salt.size()));
}

bool verifyPassword(const std::string& password, const std::string& stored) {
    const auto saltEnd = passwordPrefix.size() + 32;
    const bool recognized = stored.size() == saltEnd + 65 &&
        stored.compare(0, passwordPrefix.size(), passwordPrefix) == 0 && stored[saltEnd] == '$';
    const auto candidate = passwordHash(password, recognized
        ? stored.substr(passwordPrefix.size(), 32) : std::string(32, '0'));
    return recognized && candidate.size() == stored.size() &&
        CRYPTO_memcmp(candidate.data(), stored.data(), stored.size()) == 0;
}

std::string tokenHash(const std::string& token) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(token.data()), token.size(), digest);
    return "sha256:" + hex(digest, sizeof digest);
}

std::string sessionKey(const HttpRequestPtr& req) {
    const auto auth = req->getHeader("Authorization");
    if (auth.size() != 74 || auth.compare(0, 10, "Bearer ms_") != 0) return {};
    return tokenHash(auth.substr(7));
}

bool readCredentials(const HttpRequestPtr& req, std::string& name, std::string& password) {
    const auto json = req->getJsonObject();
    if (!json || !json->isObject() || !(*json)["username"].isString() ||
        !(*json)["password"].isString()) return false;
    name = (*json)["username"].asString();
    password = (*json)["password"].asString();
    return validUsername(name) && !password.empty() && password.size() <= 256;
}

bool sufficientPasswordLength(const std::string& password) {
    return std::count_if(password.begin(), password.end(), [](unsigned char byte) {
        return (byte & 0xc0) != 0x80;
    }) >= 12;
}

HttpResponsePtr unavailable() {
    return response(k503ServiceUnavailable, "商家账号服务暂不可用");
}
}  // namespace

MerchantIdentity requireMerchant(const HttpRequestPtr& req, const MerchantReply& reply, bool ownerOnly) {
    const auto key = sessionKey(req);
    if (key.empty()) {
        reply(response(k401Unauthorized, "请重新登录"));
        return {};
    }
    auto db = openDatabase();
    auto stmt = db ? prepare(db.get(),
        "SELECT u.id, u.role FROM merchant_sessions s JOIN merchant_users u ON u.id=s.merchant_id "
        "WHERE s.token=? AND s.enabled=1 AND s.expires_at>datetime('now','localtime') "
        "AND u.enabled=1 AND u.role IN ('owner','clerk');") : Statement(nullptr, sqlite3_finalize);
    if (!stmt) {
        reply(unavailable());
        return {};
    }
    bindText(stmt.get(), 1, key);
    const auto rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW) {
        reply(rc == SQLITE_DONE ? response(k401Unauthorized, "请重新登录") : unavailable());
        return {};
    }
    MerchantIdentity identity{sqlite3_column_int(stmt.get(), 0), text(stmt.get(), 1) == "owner"};
    if (ownerOnly && !identity.owner) {
        reply(response(k403Forbidden, "此操作仅限店主"));
        return {};
    }
    return identity;
}

bool auditMerchantAction(sqlite3* db, MerchantIdentity actor, const char* action,
                         int targetId, const std::string& detail) {
    auto stmt = prepare(db,
        "INSERT INTO merchant_audit (merchant_id, action, target_id, detail) VALUES (?, ?, ?, ?);");
    if (!stmt) return false;
    sqlite3_bind_int(stmt.get(), 1, actor.id);
    bindText(stmt.get(), 2, action);
    sqlite3_bind_int(stmt.get(), 3, targetId);
    bindText(stmt.get(), 4, detail);
    return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

void MerchantAuthController::login(const HttpRequestPtr& req, MerchantReply&& callback) {
    std::string username, password;
    if (!readCredentials(req, username, password)) {
        callback(response(k400BadRequest, "账号或密码格式不正确"));
        return;
    }
    auto db = openDatabase();
    auto user = db ? prepare(db.get(),
        "SELECT id, role, password FROM merchant_users WHERE username=? AND enabled=1 "
        "AND role IN ('owner','clerk');") : Statement(nullptr, sqlite3_finalize);
    if (!user) { callback(unavailable()); return; }
    bindText(user.get(), 1, username);
    const auto found = sqlite3_step(user.get());
    if (found != SQLITE_ROW && found != SQLITE_DONE) { callback(unavailable()); return; }
    const auto stored = found == SQLITE_ROW ? text(user.get(), 2) : std::string{};
    if (!verifyPassword(password, stored)) {
        callback(response(k401Unauthorized, "账号或密码错误，或账号已停用"));
        return;
    }
    const int id = sqlite3_column_int(user.get(), 0);
    const auto role = text(user.get(), 1);
    user.reset();

    std::array<unsigned char, 32> random{};
    if (RAND_bytes(random.data(), random.size()) != 1 || !execute(db.get(), "BEGIN IMMEDIATE;")) {
        callback(unavailable());
        return;
    }
    const auto token = "ms_" + hex(random.data(), random.size());
    auto revoke = prepare(db.get(), "UPDATE merchant_sessions SET enabled=0 WHERE merchant_id=? AND enabled=1;");
    auto issue = prepare(db.get(),
        "INSERT INTO merchant_sessions (merchant_id,token,expires_at) "
        "SELECT id,?,datetime('now','localtime','+7 days') FROM merchant_users "
        "WHERE id=? AND enabled=1 AND password=? AND role=?;");
    if (!revoke || !issue) { callback(unavailable()); return; }
    sqlite3_bind_int(revoke.get(), 1, id);
    bindText(issue.get(), 1, tokenHash(token));
    sqlite3_bind_int(issue.get(), 2, id);
    bindText(issue.get(), 3, stored);
    bindText(issue.get(), 4, role);
    if (sqlite3_step(revoke.get()) != SQLITE_DONE || sqlite3_step(issue.get()) != SQLITE_DONE ||
        sqlite3_changes(db.get()) != 1 || !execute(db.get(), "COMMIT;")) {
        callback(unavailable());
        return;
    }
    Json::Value data;
    data["merchantId"] = id;
    data["username"] = username;
    data["role"] = role;
    data["token"] = token;
    callback(response(k200OK, "success", std::move(data)));
}

void MerchantAuthController::logout(const HttpRequestPtr& req, MerchantReply&& callback) {
    const auto key = sessionKey(req);
    if (key.empty()) { callback(response(k401Unauthorized, "请重新登录")); return; }
    auto db = openDatabase();
    auto stmt = db ? prepare(db.get(), "UPDATE merchant_sessions SET enabled=0 WHERE token=?;")
                   : Statement(nullptr, sqlite3_finalize);
    if (!stmt) { callback(unavailable()); return; }
    bindText(stmt.get(), 1, key);
    callback(sqlite3_step(stmt.get()) == SQLITE_DONE ? response(k200OK, "success") : unavailable());
}

void MerchantAuthController::listStaff(const HttpRequestPtr& req, MerchantReply&& callback) {
    if (!requireMerchant(req, callback, true)) return;
    auto db = openDatabase();
    auto stmt = db ? prepare(db.get(),
        "SELECT id, username, enabled FROM merchant_users WHERE role='clerk' ORDER BY id;")
        : Statement(nullptr, sqlite3_finalize);
    if (!stmt) { callback(unavailable()); return; }
    Json::Value staff(Json::arrayValue);
    int rc;
    while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        Json::Value member;
        member["id"] = sqlite3_column_int(stmt.get(), 0);
        member["username"] = text(stmt.get(), 1);
        member["enabled"] = sqlite3_column_int(stmt.get(), 2) == 1;
        staff.append(std::move(member));
    }
    callback(rc == SQLITE_DONE ? response(k200OK, "success", std::move(staff)) : unavailable());
}

void MerchantAuthController::createStaff(const HttpRequestPtr& req, MerchantReply&& callback) {
    const auto actor = requireMerchant(req, callback, true);
    if (!actor) return;
    std::string username, password;
    if (!readCredentials(req, username, password) || !sufficientPasswordLength(password)) {
        callback(response(k400BadRequest, "账号须为字母、数字、下划线或短横线；密码至少 12 个字符"));
        return;
    }
    const auto hash = newPasswordHash(password);
    auto db = openDatabase();
    if (hash.empty() || !db || !execute(db.get(), "BEGIN IMMEDIATE;")) {
        callback(unavailable());
        return;
    }
    auto stmt = prepare(db.get(),
        "INSERT INTO merchant_users (username,password,role,enabled) VALUES (?,?,'clerk',1) "
        "ON CONFLICT(username) DO NOTHING;");
    if (!stmt) { callback(unavailable()); return; }
    bindText(stmt.get(), 1, username);
    bindText(stmt.get(), 2, hash);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) { callback(unavailable()); return; }
    if (sqlite3_changes(db.get()) != 1) {
        callback(response(k409Conflict, "该账号已存在"));
        return;
    }
    const int id = sqlite3_last_insert_rowid(db.get());
    if (!auditMerchantAction(db.get(), actor, "staff.create", id, "") ||
        !execute(db.get(), "COMMIT;")) {
        callback(unavailable());
        return;
    }
    Json::Value data;
    data["id"] = id;
    callback(response(k200OK, "success", std::move(data)));
}

void MerchantAuthController::setStaffEnabled(const HttpRequestPtr& req, MerchantReply&& callback, int id) {
    const auto actor = requireMerchant(req, callback, true);
    if (!actor) return;
    const auto json = req->getJsonObject();
    if (id <= 0 || !json || !json->isObject() || !(*json)["enabled"].isBool()) {
        callback(response(k400BadRequest, "无效的账号状态"));
        return;
    }
    const bool enabled = (*json)["enabled"].asBool();
    auto db = openDatabase();
    if (!db || !execute(db.get(), "BEGIN IMMEDIATE;")) { callback(unavailable()); return; }
    auto stmt = prepare(db.get(), "UPDATE merchant_users SET enabled=? WHERE id=? AND role='clerk';");
    if (!stmt) { callback(unavailable()); return; }
    sqlite3_bind_int(stmt.get(), 1, enabled);
    sqlite3_bind_int(stmt.get(), 2, id);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) { callback(unavailable()); return; }
    if (sqlite3_changes(db.get()) != 1) {
        callback(response(k404NotFound, "店员账号不存在"));
        return;
    }
    if (!auditMerchantAction(db.get(), actor, enabled ? "staff.enable" : "staff.disable", id, "") ||
        !execute(db.get(), "COMMIT;")) {
        callback(unavailable());
        return;
    }
    callback(response(k200OK, "success"));
}
