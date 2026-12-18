#include "OrderController.h"
#include "MerchantAccess.h"
#include "CustomerAuthController.h"

#include <sqlite3.h>
#include <openssl/sha.h>

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

struct OrderItemSnapshot {
    int productId;
    int variantId;
    std::string productName;
    std::string variantName;
    std::string imageUrl;
    std::string unit;
    double price;
    int stock;
    int quantity;
};

bool openDatabase(sqlite3** db) {
    const std::vector<std::string> paths = {
        "../data/snackshop.db",
        "data/snackshop.db"
    };

    for (const auto& path : paths) {
        int rc = sqlite3_open_v2(
            path.c_str(),
            db,
            SQLITE_OPEN_READWRITE,
            nullptr
        );

        if (rc == SQLITE_OK) {
            sqlite3_busy_timeout(*db, 2000);
            return true;
        }

        if (*db != nullptr) {
            sqlite3_close(*db);
            *db = nullptr;
        }
    }

    return false;
}

Json::Value makeErrorResponse(const std::string& message) {
    Json::Value result;
    result["code"] = 1;
    result["message"] = message;
    result["data"] = Json::objectValue;
    return result;
}

HttpResponsePtr makeJsonResponse(
    const Json::Value& body,
    HttpStatusCode statusCode = k200OK
) {
    auto resp = HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(statusCode);
    resp->addHeader("Cache-Control", "no-store");
    return resp;
}

std::string getTextColumn(sqlite3_stmt* stmt, int index) {
    const unsigned char* text = sqlite3_column_text(stmt, index);
    if (text == nullptr) {
        return "";
    }

    return reinterpret_cast<const char*>(text);
}

bool execSql(sqlite3* db, const char* sql, std::string& error) {
    char* errMsg = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errMsg);

    if (rc != SQLITE_OK) {
        if (errMsg != nullptr) {
            error = errMsg;
            sqlite3_free(errMsg);
        } else {
            error = sqlite3_errmsg(db);
        }

        return false;
    }

    return true;
}

bool validRequestId(const Json::Value& value) {
    if (!value.isString()) return false;
    const auto id = value.asString();
    return !id.empty() && id.size() <= 80 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}

Json::Value orderResult(Json::Int64 id, const std::string& name, const std::string& phone,
                        const std::string& remark, double amount, const std::string& pickupType,
                        const std::string& status) {
    Json::Value result;
    result["code"] = 0;
    result["message"] = "success";
    auto& data = result["data"];
    data["id"] = id;
    data["customerName"] = name;
    data["customerPhone"] = phone;
    data["remark"] = remark;
    data["totalAmount"] = amount;
    data["pickupType"] = pickupType;
    data["status"] = status;
    return result;
}

std::string orderPayloadHash(const std::string& name, const std::string& phone,
                             const std::string& remark, const std::string& pickupType,
                             const std::map<int, int>& quantities) {
    Json::Value payload(Json::arrayValue);
    payload.append(name);
    payload.append(phone);
    payload.append(remark);
    payload.append(pickupType);
    for (const auto& [variantId, quantity] : quantities) {
        payload.append(variantId);
        payload.append(quantity);
    }
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    const auto encoded = Json::writeString(writer, payload);
    unsigned char bytes[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size(), bytes);
    constexpr char digits[] = "0123456789abcdef";
    std::string hash;
    hash.reserve(sizeof bytes * 2);
    for (const auto byte : bytes) {
        hash += digits[byte >> 4];
        hash += digits[byte & 15];
    }
    return hash;
}

HttpResponsePtr replayOrder(sqlite3* db, const std::string& customerId,
                            const std::string& requestId, const std::string& hash) {
    sqlite3_stmt* raw = nullptr;
    const auto prepared = sqlite3_prepare_v2(db,
        "SELECT s.payload_hash, o.id, o.customer_name, o.customer_phone, o.remark, "
        "o.total_amount, o.pickup_type, o.status FROM order_submissions s "
        "JOIN orders o ON o.id=s.order_id AND o.customer_id=s.customer_id "
        "WHERE s.customer_id=? AND s.request_id=?;", -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    if (prepared != SQLITE_OK) {
        return makeJsonResponse(makeErrorResponse("下单服务暂不可用"), k503ServiceUnavailable);
    }
    sqlite3_bind_text(raw, 1, customerId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 2, requestId.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(raw);
    if (rc == SQLITE_DONE) return nullptr;
    if (rc != SQLITE_ROW) {
        return makeJsonResponse(makeErrorResponse("下单服务暂不可用"), k503ServiceUnavailable);
    }
    if (getTextColumn(raw, 0) != hash) {
        return makeJsonResponse(makeErrorResponse("提交编号已用于不同的订单，请先查看我的订单"),
                                k409Conflict);
    }
    return makeJsonResponse(orderResult(sqlite3_column_int64(raw, 1),
        getTextColumn(raw, 2), getTextColumn(raw, 3), getTextColumn(raw, 4),
        sqlite3_column_double(raw, 5), getTextColumn(raw, 6), getTextColumn(raw, 7)));
}

bool recordOrderSubmission(sqlite3* db, const std::string& customerId, const std::string& requestId,
                           const std::string& hash, sqlite3_int64 orderId) {
    sqlite3_stmt* raw = nullptr;
    const auto prepared = sqlite3_prepare_v2(db,
        "INSERT INTO order_submissions(customer_id,request_id,payload_hash,order_id) VALUES (?,?,?,?);",
        -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    if (prepared != SQLITE_OK) return false;
    sqlite3_bind_text(raw, 1, customerId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 2, requestId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 3, hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(raw, 4, orderId);
    return sqlite3_step(raw) == SQLITE_DONE;
}

}  // namespace

bool restoreOrderStock(sqlite3* db, int orderId, std::string& error)
{
    const char* querySql =
        "SELECT variant_id, quantity "
        "FROM order_items "
        "WHERE order_id = ?;";

    sqlite3_stmt* queryStmt = nullptr;
    int rc = sqlite3_prepare_v2(db, querySql, -1, &queryStmt, nullptr);

    if (rc != SQLITE_OK) {
        error = sqlite3_errmsg(db);
        return false;
    }

    const char* updateSql =
        "UPDATE product_variants "
        "SET stock = stock + ? "
        "WHERE id = ?;";

    sqlite3_stmt* updateStmt = nullptr;
    rc = sqlite3_prepare_v2(db, updateSql, -1, &updateStmt, nullptr);

    if (rc != SQLITE_OK) {
        error = sqlite3_errmsg(db);
        sqlite3_finalize(queryStmt);
        return false;
    }

    sqlite3_bind_int(queryStmt, 1, orderId);

    while ((rc = sqlite3_step(queryStmt)) == SQLITE_ROW) {
        int variantId = sqlite3_column_int(queryStmt, 0);
        int quantity = sqlite3_column_int(queryStmt, 1);

        sqlite3_reset(updateStmt);
        sqlite3_clear_bindings(updateStmt);

        sqlite3_bind_int(updateStmt, 1, quantity);
        sqlite3_bind_int(updateStmt, 2, variantId);

        int updateRc = sqlite3_step(updateStmt);

        if (updateRc != SQLITE_DONE) {
            error = sqlite3_errmsg(db);
            sqlite3_finalize(updateStmt);
            sqlite3_finalize(queryStmt);
            return false;
        }
    }

    if (rc != SQLITE_DONE) {
        error = sqlite3_errmsg(db);
        sqlite3_finalize(updateStmt);
        sqlite3_finalize(queryStmt);
        return false;
    }

    sqlite3_finalize(updateStmt);
    sqlite3_finalize(queryStmt);

    return true;
}

void OrderController::createOrder(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    const auto customerId = requireCustomerId(req, callback);
    if (customerId.empty()) {
        return;
    }
    auto json = req->getJsonObject();

    if (!json || !json->isObject() || !(*json)["items"].isArray()) {
        callback(makeJsonResponse(
            makeErrorResponse("invalid request body"),
            k400BadRequest
        ));
        return;
    }

    const Json::Value& items = (*json)["items"];

    if (items.empty() || items.size() > 100 || !validRequestId((*json)["requestId"])) {
        callback(makeJsonResponse(
            makeErrorResponse("商品清单或提交编号无效，请检查购物车并更新小程序"),
            k400BadRequest
        ));
        return;
    }
    const auto requestId = (*json)["requestId"].asString();
    std::map<int, int> quantities;
    for (const auto& item : items) {
        if (!item.isObject() || !item["variantId"].isInt() || !item["quantity"].isInt() ||
            item["variantId"].asInt() <= 0 || item["quantity"].asInt() <= 0) {
            callback(makeJsonResponse(makeErrorResponse("无效的商品规格或数量"), k400BadRequest));
            return;
        }
        auto& total = quantities[item["variantId"].asInt()];
        const int quantity = item["quantity"].asInt();
        if (quantity > std::numeric_limits<int>::max() - total) {
            callback(makeJsonResponse(makeErrorResponse("商品数量超出范围"), k400BadRequest));
            return;
        }
        total += quantity;
    }

    if (!json->isMember("customerName") || !(*json)["customerName"].isString()) {
        callback(makeJsonResponse(
            makeErrorResponse("customerName is required"),
            k400BadRequest
        ));
        return;
    }

    if (!json->isMember("customerPhone") || !(*json)["customerPhone"].isString()) {
        callback(makeJsonResponse(
            makeErrorResponse("customerPhone is required"),
            k400BadRequest
        ));
        return;
    }

    std::string customerName = (*json)["customerName"].asString();
    std::string customerPhone = (*json)["customerPhone"].asString();

    if (customerName.empty()) {
        callback(makeJsonResponse(
            makeErrorResponse("customerName cannot be empty"),
            k400BadRequest
        ));
        return;
    }

    if (customerPhone.empty()) {
        callback(makeJsonResponse(
            makeErrorResponse("customerPhone cannot be empty"),
            k400BadRequest
        ));
        return;
    }

    std::string remark = "";
    if (json->isMember("remark") && (*json)["remark"].isString()) {
        remark = (*json)["remark"].asString();
    }

    std::string pickupType = "到店自提";
    if (json->isMember("pickupType") && (*json)["pickupType"].isString()) {
        pickupType = (*json)["pickupType"].asString();
    }

    sqlite3* db = nullptr;

    if (!openDatabase(&db)) {
        callback(makeJsonResponse(
            makeErrorResponse("failed to open database"),
            k500InternalServerError
        ));
        return;
    }

    const auto hash = orderPayloadHash(customerName, customerPhone, remark, pickupType, quantities);
    std::string error;
    if (!execSql(db, "BEGIN IMMEDIATE;", error)) {
        sqlite3_close(db);
        callback(makeJsonResponse(
            makeErrorResponse("门店正在处理其他订单，请稍后重试"),
            k503ServiceUnavailable
        ));
        return;
    }
    if (const auto previous = replayOrder(db, customerId, requestId, hash)) {
        sqlite3_close(db);
        callback(previous);
        return;
    }

    const char* queryVariantSql =
        "SELECT v.id, v.product_id, p.name, v.variant_name, "
        "v.price, v.stock, v.image_url, p.main_image_url, v.unit "
        "FROM product_variants v "
        "JOIN products p ON v.product_id = p.id "
        "WHERE v.id = ? AND v.enabled = 1 AND p.enabled = 1;";

    sqlite3_stmt* queryStmt = nullptr;
    int rc = sqlite3_prepare_v2(db, queryVariantSql, -1, &queryStmt, nullptr);

    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare variant query: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    std::vector<OrderItemSnapshot> snapshots;
    double totalAmount = 0.0;

    for (const auto& [variantId, quantity] : quantities) {
        sqlite3_reset(queryStmt);
        sqlite3_clear_bindings(queryStmt);
        sqlite3_bind_int(queryStmt, 1, variantId);

        rc = sqlite3_step(queryStmt);

        if (rc != SQLITE_ROW) {
            sqlite3_finalize(queryStmt);
            execSql(db, "ROLLBACK;", error);
            sqlite3_close(db);

            callback(makeJsonResponse(
                makeErrorResponse("variant not found or disabled"),
                k400BadRequest
            ));
            return;
        }

        int realVariantId = sqlite3_column_int(queryStmt, 0);
        int productId = sqlite3_column_int(queryStmt, 1);
        std::string productName = getTextColumn(queryStmt, 2);
        std::string variantName = getTextColumn(queryStmt, 3);
        double price = sqlite3_column_double(queryStmt, 4);
        int stock = sqlite3_column_int(queryStmt, 5);

        std::string variantImageUrl = getTextColumn(queryStmt, 6);
        std::string mainImageUrl = getTextColumn(queryStmt, 7);

        std::string imageUrl = !variantImageUrl.empty()
            ? variantImageUrl
            : mainImageUrl;

        std::string unit = getTextColumn(queryStmt, 8);

        if (unit.empty()) {
            unit = "件";
        }
        
        if (quantity > stock) {
            sqlite3_finalize(queryStmt);
            execSql(db, "ROLLBACK;", error);
            sqlite3_close(db);

            callback(makeJsonResponse(
                makeErrorResponse(
                    "insufficient stock for product: " +
                    productName + " " + variantName
                ),
                k400BadRequest
            ));
            return;
        }

        snapshots.push_back(OrderItemSnapshot{
            productId,
            realVariantId,
            productName,
            variantName,
            imageUrl,
            unit,
            price,
            stock,
            quantity
        });

        totalAmount += price * quantity;
    }

    sqlite3_finalize(queryStmt);

    const char* insertOrderSql =
        "INSERT INTO orders "
        "(customer_id, customer_name, customer_phone, remark, total_amount, status, pickup_type, created_at) "
        "VALUES (?, ?, ?, ?, ?, '待商家确认', ?, datetime('now', 'localtime'));";

    sqlite3_stmt* insertOrderStmt = nullptr;
    rc = sqlite3_prepare_v2(db, insertOrderSql, -1, &insertOrderStmt, nullptr);

    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare order insert: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_bind_text(insertOrderStmt, 1, customerId.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insertOrderStmt, 2, customerName.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insertOrderStmt, 3, customerPhone.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insertOrderStmt, 4, remark.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(insertOrderStmt, 5, totalAmount);
    sqlite3_bind_text(insertOrderStmt, 6, pickupType.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(insertOrderStmt);

    if (rc != SQLITE_DONE) {
        sqlite3_finalize(insertOrderStmt);
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to insert order: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_finalize(insertOrderStmt);

    long long orderId = sqlite3_last_insert_rowid(db);

    const char* insertItemSql =
        "INSERT INTO order_items "
        "(order_id, product_id, variant_id, product_name, variant_name, image_url, unit, price, quantity) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);";

    const char* updateStockSql =
        "UPDATE product_variants "
        "SET stock = stock - ? "
        "WHERE id = ? AND stock >= ?;";

    sqlite3_stmt* insertItemStmt = nullptr;
    sqlite3_stmt* updateStockStmt = nullptr;

    rc = sqlite3_prepare_v2(db, insertItemSql, -1, &insertItemStmt, nullptr);
    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare item insert: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    rc = sqlite3_prepare_v2(db, updateStockSql, -1, &updateStockStmt, nullptr);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(insertItemStmt);
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare variant stock update: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    for (const auto& product : snapshots) {
        sqlite3_reset(insertItemStmt);
        sqlite3_clear_bindings(insertItemStmt);

        sqlite3_bind_int64(insertItemStmt, 1, orderId);
        sqlite3_bind_int(insertItemStmt, 2, product.productId);
        sqlite3_bind_int(insertItemStmt, 3, product.variantId);
        sqlite3_bind_text(insertItemStmt, 4, product.productName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertItemStmt, 5, product.variantName.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertItemStmt, 6, product.imageUrl.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertItemStmt, 7, product.unit.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(insertItemStmt, 8, product.price);
        sqlite3_bind_int(insertItemStmt, 9, product.quantity);

        rc = sqlite3_step(insertItemStmt);

        if (rc != SQLITE_DONE) {
            sqlite3_finalize(insertItemStmt);
            sqlite3_finalize(updateStockStmt);
            execSql(db, "ROLLBACK;", error);
            std::string dbError = sqlite3_errmsg(db);
            sqlite3_close(db);

            callback(makeJsonResponse(
                makeErrorResponse("failed to insert order item: " + dbError),
                k500InternalServerError
            ));
            return;
        }

        sqlite3_reset(updateStockStmt);
        sqlite3_clear_bindings(updateStockStmt);

        sqlite3_bind_int(updateStockStmt, 1, product.quantity);
        sqlite3_bind_int(updateStockStmt, 2, product.variantId);
        sqlite3_bind_int(updateStockStmt, 3, product.quantity);

        rc = sqlite3_step(updateStockStmt);

        if (rc != SQLITE_DONE || sqlite3_changes(db) == 0) {
            sqlite3_finalize(insertItemStmt);
            sqlite3_finalize(updateStockStmt);
            execSql(db, "ROLLBACK;", error);
            sqlite3_close(db);

            callback(makeJsonResponse(
                makeErrorResponse("failed to update variant stock"),
                k500InternalServerError
            ));
            return;
        }
    }

    sqlite3_finalize(insertItemStmt);
    sqlite3_finalize(updateStockStmt);

    if (!recordOrderSubmission(db, customerId, requestId, hash, orderId)) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);
        callback(makeJsonResponse(makeErrorResponse("下单服务暂不可用"), k503ServiceUnavailable));
        return;
    }

    if (!execSql(db, "COMMIT;", error)) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to commit order: " + error),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_close(db);

    callback(makeJsonResponse(orderResult(orderId, customerName, customerPhone, remark,
                                          totalAmount, pickupType, "待商家确认")));
}

void OrderController::listOrders(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    const auto customerId = requireCustomerId(req, callback);
    if (customerId.empty()) {
        return;
    }

    sqlite3* db = nullptr;

    if (!openDatabase(&db)) {
        callback(makeJsonResponse(
            makeErrorResponse("failed to open database"),
            k500InternalServerError
        ));
        return;
    }

    const char* orderSql =
        "SELECT id, customer_name, customer_phone, remark, total_amount, status, pickup_type, created_at "
        "FROM orders "
        "WHERE customer_id = ? "
        "ORDER BY id DESC;";

    sqlite3_stmt* orderStmt = nullptr;
    int rc = sqlite3_prepare_v2(db, orderSql, -1, &orderStmt, nullptr);

    if (rc != SQLITE_OK) {
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to query orders: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_bind_text(orderStmt, 1, customerId.c_str(), -1, SQLITE_TRANSIENT);

    const char* itemSql =
        "SELECT product_id, product_name, variant_id, variant_name, image_url, unit, price, quantity "
        "FROM order_items "
        "WHERE order_id = ? "
        "ORDER BY id ASC;";

    sqlite3_stmt* itemStmt = nullptr;
    rc = sqlite3_prepare_v2(db, itemSql, -1, &itemStmt, nullptr);

    if (rc != SQLITE_OK) {
        sqlite3_finalize(orderStmt);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare order item query: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    Json::Value orders(Json::arrayValue);

    while ((rc = sqlite3_step(orderStmt)) == SQLITE_ROW) {
        long long orderId = sqlite3_column_int64(orderStmt, 0);

        Json::Value order;
        order["id"] = static_cast<Json::Int64>(orderId);
        order["customerName"] = getTextColumn(orderStmt, 1);
        order["customerPhone"] = getTextColumn(orderStmt, 2);
        order["remark"] = getTextColumn(orderStmt, 3);
        order["totalAmount"] = sqlite3_column_double(orderStmt, 4);
        order["status"] = getTextColumn(orderStmt, 5);
        order["pickupType"] = getTextColumn(orderStmt, 6);
        order["createdAt"] = getTextColumn(orderStmt, 7);

        Json::Value orderItems(Json::arrayValue);

        sqlite3_reset(itemStmt);
        sqlite3_clear_bindings(itemStmt);
        sqlite3_bind_int64(itemStmt, 1, orderId);

        while (sqlite3_step(itemStmt) == SQLITE_ROW) {
            Json::Value product;
            product["id"] = sqlite3_column_int(itemStmt, 0);
            product["productId"] = sqlite3_column_int(itemStmt, 0);
            product["name"] = getTextColumn(itemStmt, 1);
            product["variantId"] = sqlite3_column_int(itemStmt, 2);
            product["variantName"] = getTextColumn(itemStmt, 3);
            product["imageUrl"] = getTextColumn(itemStmt, 4);

            std::string unit = getTextColumn(itemStmt, 5);
            if (unit.empty()) {
                unit = "件";
            }

            product["unit"] = unit;
            product["price"] = sqlite3_column_double(itemStmt, 6);
            product["quantity"] = sqlite3_column_int(itemStmt, 7);

            orderItems.append(product);
        }

        order["items"] = orderItems;
        orders.append(order);
    }

    sqlite3_finalize(itemStmt);
    sqlite3_finalize(orderStmt);
    sqlite3_close(db);

    Json::Value result;
    result["code"] = 0;
    result["message"] = "success";
    result["data"] = orders;

    callback(makeJsonResponse(result));
}

void OrderController::updateOrderStatus(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    int orderId)
{
    const auto actor = requireMerchant(req, callback);
    if (!actor) return;

    auto json = req->getJsonObject();

    if (!json || !json->isMember("status") || !(*json)["status"].isString()) {
        callback(makeJsonResponse(
            makeErrorResponse("invalid request body"),
            k400BadRequest
        ));
        return;
    }

    std::string status = (*json)["status"].asString();
    if (!actor.owner && status != "已接单" && status != "已完成") {
        callback(makeJsonResponse(makeErrorResponse("此操作仅限店主"), k403Forbidden));
        return;
    }

    if (status != "待商家确认" &&
        status != "已接单" &&
        status != "待自提" &&
        status != "已完成" &&
        status != "已取消") {
        callback(makeJsonResponse(
            makeErrorResponse("invalid order status"),
            k400BadRequest
        ));
        return;
    }

    sqlite3* db = nullptr;

    if (!openDatabase(&db)) {
        callback(makeJsonResponse(
            makeErrorResponse("failed to open database"),
            k500InternalServerError
        ));
        return;
    }

    std::string error;
    if (!execSql(db, "BEGIN IMMEDIATE;", error)) {
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("门店正在处理其他订单，请稍后重试"),
            k503ServiceUnavailable
        ));
        return;
    }

    const char* querySql =
        "SELECT status "
        "FROM orders "
        "WHERE id = ? "
        "LIMIT 1;";

    sqlite3_stmt* queryStmt = nullptr;
    int rc = sqlite3_prepare_v2(db, querySql, -1, &queryStmt, nullptr);

    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare order query: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_bind_int(queryStmt, 1, orderId);

    rc = sqlite3_step(queryStmt);

    if (rc != SQLITE_ROW) {
        sqlite3_finalize(queryStmt);
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("order not found"),
            k404NotFound
        ));
        return;
    }

    std::string currentStatus = getTextColumn(queryStmt, 0);
    sqlite3_finalize(queryStmt);

    const bool pending = currentStatus == "待商家确认";
    const bool accepted = currentStatus == "已接单";
    const bool awaitingPickup = currentStatus == "待自提";
    const bool allowed =
        (pending && (status == "已接单" || status == "已取消")) ||
        (accepted && (status == "待自提" || status == "已完成" || status == "已取消")) ||
        (awaitingPickup && (status == "已完成" || status == "已取消")) ||
        (currentStatus == "已完成" && status == "已完成");
    if (!allowed) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);
        callback(makeJsonResponse(makeErrorResponse("当前订单状态无法执行此操作"), k400BadRequest));
        return;
    }

    if (status == "已取消") {
        if (!restoreOrderStock(db, orderId, error)) {
            execSql(db, "ROLLBACK;", error);
            sqlite3_close(db);

            callback(makeJsonResponse(
                makeErrorResponse("failed to restore stock: " + error),
                k500InternalServerError
            ));
            return;
        }
    }

    const char* updateSql =
        "UPDATE orders "
        "SET status = ? "
        "WHERE id = ?;";

    sqlite3_stmt* updateStmt = nullptr;
    rc = sqlite3_prepare_v2(db, updateSql, -1, &updateStmt, nullptr);

    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare status update: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_bind_text(updateStmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(updateStmt, 2, orderId);

    rc = sqlite3_step(updateStmt);

    if (rc != SQLITE_DONE) {
        sqlite3_finalize(updateStmt);
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to update order status: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_finalize(updateStmt);

    int changedRows = sqlite3_changes(db);

    if (changedRows == 0) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("order not found"),
            k404NotFound
        ));
        return;
    }

    if (currentStatus != status &&
        !auditMerchantAction(db, actor, "order.status", orderId, currentStatus + " -> " + status)) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);
        callback(makeJsonResponse(makeErrorResponse("failed to audit order update"), k500InternalServerError));
        return;
    }

    if (!execSql(db, "COMMIT;", error)) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to commit status update: " + error),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_close(db);

    Json::Value data;
    data["id"] = orderId;
    data["status"] = status;

    Json::Value result;
    result["code"] = 0;
    result["message"] = "success";
    result["data"] = data;

    callback(makeJsonResponse(result));
}

void OrderController::cancelOrder(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    int orderId)
{
    const auto customerId = requireCustomerId(req, callback);
    if (customerId.empty()) {
        return;
    }

    sqlite3* db = nullptr;

    if (!openDatabase(&db)) {
        callback(makeJsonResponse(
            makeErrorResponse("failed to open database"),
            k500InternalServerError
        ));
        return;
    }

    std::string error;
    if (!execSql(db, "BEGIN IMMEDIATE;", error)) {
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("门店正在处理其他订单，请稍后重试"),
            k503ServiceUnavailable
        ));
        return;
    }

    const char* querySql =
        "SELECT status "
        "FROM orders "
        "WHERE id = ? AND customer_id = ? "
        "LIMIT 1;";

    sqlite3_stmt* queryStmt = nullptr;
    int rc = sqlite3_prepare_v2(db, querySql, -1, &queryStmt, nullptr);

    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare cancel order query: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_bind_int(queryStmt, 1, orderId);
    sqlite3_bind_text(queryStmt, 2, customerId.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(queryStmt);

    if (rc != SQLITE_ROW) {
        sqlite3_finalize(queryStmt);
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("order not found"),
            k404NotFound
        ));
        return;
    }

    std::string currentStatus = getTextColumn(queryStmt, 0);
    sqlite3_finalize(queryStmt);

    if (currentStatus != "待商家确认") {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("only pending orders can be cancelled by customer"),
            k400BadRequest
        ));
        return;
    }

    if (!restoreOrderStock(db, orderId, error)) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to restore stock: " + error),
            k500InternalServerError
        ));
        return;
    }

    const char* updateSql =
        "UPDATE orders "
        "SET status = '已取消' "
        "WHERE id = ? "
        "AND customer_id = ? "
        "AND status = '待商家确认';";

    sqlite3_stmt* updateStmt = nullptr;
    rc = sqlite3_prepare_v2(db, updateSql, -1, &updateStmt, nullptr);

    if (rc != SQLITE_OK) {
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare cancel order update: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_bind_int(updateStmt, 1, orderId);
    sqlite3_bind_text(updateStmt, 2, customerId.c_str(), -1, SQLITE_TRANSIENT);

    rc = sqlite3_step(updateStmt);

    if (rc != SQLITE_DONE) {
        sqlite3_finalize(updateStmt);
        execSql(db, "ROLLBACK;", error);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to cancel order: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_finalize(updateStmt);

    int changedRows = sqlite3_changes(db);

    if (changedRows == 0) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("only pending orders can be cancelled by customer"),
            k400BadRequest
        ));
        return;
    }

    if (!execSql(db, "COMMIT;", error)) {
        execSql(db, "ROLLBACK;", error);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to commit cancel order: " + error),
            k500InternalServerError
        ));
        return;
    }

    sqlite3_close(db);

    Json::Value data;
    data["id"] = orderId;
    data["status"] = "已取消";

    Json::Value result;
    result["code"] = 0;
    result["message"] = "success";
    result["data"] = data;

    callback(makeJsonResponse(result));
}

void OrderController::listMerchantOrders(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    if (!requireMerchant(req, callback)) return;

    sqlite3* db = nullptr;

    if (!openDatabase(&db)) {
        callback(makeJsonResponse(
            makeErrorResponse("failed to open database"),
            k500InternalServerError
        ));
        return;
    }

    const char* orderSql =
        "SELECT id, customer_name, customer_phone, remark, total_amount, status, pickup_type, created_at "
        "FROM orders "
        "ORDER BY id DESC;";

    sqlite3_stmt* orderStmt = nullptr;
    int rc = sqlite3_prepare_v2(db, orderSql, -1, &orderStmt, nullptr);

    if (rc != SQLITE_OK) {
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to query merchant orders: " + dbError),
            k500InternalServerError
        ));
        return;
    }
    
    const char* itemSql =
        "SELECT product_id, product_name, variant_id, variant_name, image_url, unit, price, quantity "
        "FROM order_items "
        "WHERE order_id = ? "
        "ORDER BY id ASC;";

    sqlite3_stmt* itemStmt = nullptr;
    rc = sqlite3_prepare_v2(db, itemSql, -1, &itemStmt, nullptr);

    if (rc != SQLITE_OK) {
        sqlite3_finalize(orderStmt);
        std::string dbError = sqlite3_errmsg(db);
        sqlite3_close(db);

        callback(makeJsonResponse(
            makeErrorResponse("failed to prepare merchant order item query: " + dbError),
            k500InternalServerError
        ));
        return;
    }

    Json::Value orders(Json::arrayValue);

    while ((rc = sqlite3_step(orderStmt)) == SQLITE_ROW) {
        long long orderId = sqlite3_column_int64(orderStmt, 0);

        Json::Value order;
        order["id"] = static_cast<Json::Int64>(orderId);
        order["customerName"] = getTextColumn(orderStmt, 1);
        order["customerPhone"] = getTextColumn(orderStmt, 2);
        order["remark"] = getTextColumn(orderStmt, 3);
        order["totalAmount"] = sqlite3_column_double(orderStmt, 4);
        order["status"] = getTextColumn(orderStmt, 5);
        order["pickupType"] = getTextColumn(orderStmt, 6);
        order["createdAt"] = getTextColumn(orderStmt, 7);

        Json::Value orderItems(Json::arrayValue);

        sqlite3_reset(itemStmt);
        sqlite3_clear_bindings(itemStmt);
        sqlite3_bind_int64(itemStmt, 1, orderId);

        while (sqlite3_step(itemStmt) == SQLITE_ROW) {
            Json::Value product;
            product["id"] = sqlite3_column_int(itemStmt, 0);
            product["productId"] = sqlite3_column_int(itemStmt, 0);
            product["name"] = getTextColumn(itemStmt, 1);
            product["variantId"] = sqlite3_column_int(itemStmt, 2);
            product["variantName"] = getTextColumn(itemStmt, 3);
            product["imageUrl"] = getTextColumn(itemStmt, 4);

            std::string unit = getTextColumn(itemStmt, 5);
            if (unit.empty()) {
                unit = "件";
            }

            product["unit"] = unit;
            product["price"] = sqlite3_column_double(itemStmt, 6);
            product["quantity"] = sqlite3_column_int(itemStmt, 7);

            orderItems.append(product);
        }

        order["items"] = orderItems;
        orders.append(order);
    }

    sqlite3_finalize(itemStmt);
    sqlite3_finalize(orderStmt);
    sqlite3_close(db);

    Json::Value result;
    result["code"] = 0;
    result["message"] = "success";
    result["data"] = orders;

    callback(makeJsonResponse(result));
}
