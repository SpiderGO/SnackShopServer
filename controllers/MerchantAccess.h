#pragma once

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <sqlite3.h>

using MerchantReply = std::function<void(const drogon::HttpResponsePtr&)>;

struct MerchantIdentity {
    int id = 0;
    bool owner = false;
    explicit operator bool() const { return id != 0; }
};

MerchantIdentity requireMerchant(const drogon::HttpRequestPtr& req,
                                 const MerchantReply& reply, bool ownerOnly = false);
bool auditMerchantAction(sqlite3* db, MerchantIdentity actor, const char* action,
                         int targetId, const std::string& detail);
