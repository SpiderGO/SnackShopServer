#pragma once

#include <drogon/HttpController.h>

class CustomerAuthController : public drogon::HttpController<CustomerAuthController>
{
public:
    METHOD_LIST_BEGIN
    ADD_METHOD_TO(CustomerAuthController::login, "/api/customer/login", drogon::Post);
    METHOD_LIST_END

    void login(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback);
};

// Returns an empty string after sending an error response if authentication fails.
std::string requireCustomerId(
    const drogon::HttpRequestPtr& req,
    const std::function<void(const drogon::HttpResponsePtr&)>& callback);
