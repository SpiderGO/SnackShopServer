# 用户订单授权

后端需要设置用户端小程序对应的 `SNACKSHOP_WECHAT_APP_ID` 和 `SNACKSHOP_WECHAT_APP_SECRET`。密钥通过部署环境注入。保持数据库备份，并在目标库已有 `orders` 表后应用迁移。

```bash
sqlite3 data/snackshop.db '.read sql/customer_sessions.sql'
```

小程序用 `wx.login` 获取一次性登录凭证，并向 `POST /api/customer/login` 发送 `{"code":"…"}`。服务端通过微信校验后签发七天有效的用户会话。用户的创建订单、订单列表和取消请求都需要 `Authorization: Bearer <token>`。服务端会忽略客户端的 `customerId`。商家接口还是使用原有商家会话。

同一 AppID 下，同一个微信账号重新登录后仍能读取已有订单。旧版本的本地 `customerId` 无法证明微信身份，旧订单仍能在商家端查看。如需认领旧订单，应另行建立人工核验流程。

部署时请为用户端配置 HTTPS，并让新版用户端与新版后端一起切换。新版后端拒绝旧版客户端的匿名订单请求。

## 本地验收

```bash
python3 test/order_authorization.py
```

测试在临时目录生成 SQLite 库、构建备用端口的服务，并使用本地模拟微信服务。真实微信验收需要用户端 AppID 对应的 AppSecret、服务端出网，以及两个有测试访问权限的微信账号。
