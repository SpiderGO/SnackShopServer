#pragma once

#include <drogon/HttpController.h>

using namespace drogon;

class MerchantAuthController : public HttpController<MerchantAuthController>
{
public:
    METHOD_LIST_BEGIN

    ADD_METHOD_TO(
        MerchantAuthController::login,
        "/api/merchant/login",
        Post);

    ADD_METHOD_TO(
        MerchantAuthController::logout,
        "/api/merchant/logout",
        Post);

    ADD_METHOD_TO(MerchantAuthController::listStaff, "/api/merchant/staff", Get);
    ADD_METHOD_TO(MerchantAuthController::createStaff, "/api/merchant/staff", Post);
    ADD_METHOD_TO(MerchantAuthController::setStaffEnabled, "/api/merchant/staff/{1}/enabled", Patch);

    METHOD_LIST_END

    void login(
        const HttpRequestPtr& req,
        std::function<void(const HttpResponsePtr&)>&& callback);
        
    void logout(
        const HttpRequestPtr& req,
        std::function<void(const HttpResponsePtr&)>&& callback);

    void listStaff(const HttpRequestPtr& req,
                   std::function<void(const HttpResponsePtr&)>&& callback);
    void createStaff(const HttpRequestPtr& req,
                     std::function<void(const HttpResponsePtr&)>&& callback);
    void setStaffEnabled(const HttpRequestPtr& req,
                         std::function<void(const HttpResponsePtr&)>&& callback, int id);
};
