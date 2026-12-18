# 商家账号与权限

店主可处理订单、管理商品和库存、创建/停用店员。店员可查看订单、接单、完成已接单或待自提订单。商家取消订单仅限店主。用户端下单和取消仍使用用户微信会话。

## 首次部署

先备份目标数据库。已有数据库需执行下面的迁移，空数据库先初始化原有 `merchant_users.sql` 和 `merchant_sessions.sql`。迁移会停用旧明文账号和旧格式会话，且可以重复执行。尽量在维护窗口完成迁移、创建店主和重启后端。

```bash
sqlite3 data/snackshop.db '.read sql/merchant_access.sql'
python3 scripts/provision_merchant_owner.py data/snackshop.db shop_owner
```

脚本会提示输入并确认密码。需要重置已有店主密码时，将 `--reset` 添加到同一条命令。店主在商家小程序的「我的 → 店员账号管理」添加、启用或停用店员。停用会撤销会话，重新启用后需要重新登录。正式环境通过 HTTPS 登录。

密码以带随机盐的 PBKDF2-HMAC-SHA256 存储。商家会话在数据库中只保存令牌摘要。订单状态、手工库存和店员账号操作保存在 `merchant_audit` 表，并与业务写入一起提交。

```bash
python3 test/order_authorization.py
```

验收脚本使用独立的临时数据，覆盖店主和店员权限、停用撤销、审计以及原有用户订单权限。
