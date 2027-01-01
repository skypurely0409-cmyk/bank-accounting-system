# 第一阶段验证记录

## 环境与结果

在本机 macOS、Python 3.14.2、Clang C++17 与系统 SQLite C 库下验证。

测试构建使用 `-DBANK_TESTING -fsanitize=address,undefined -Wall -Wextra -Wpedantic -Werror`。23 组自动化测试全部通过；未报告 AddressSanitizer 或 UndefinedBehaviorSanitizer 错误。正常服务另行编译，不启用故障钩子。

## 覆盖范围

| 主题 | 验证内容 |
| --- | --- |
| 输入与金额 | 非法账号、重复账号、负数、零、超限金额、两位小数精度 |
| 多态规则 | 储蓄不可透支、信用各档边界及负余额 |
| 转账 | 双方余额正确、总余额守恒、自转账及不存在账号被拒绝、转账不可使用透支额度 |
| 失败回滚 | 收款方超限、扣款后抛异常、写流水时报错，余额和成功回执全部回滚 |
| 进程退出 | 提交前强制退出，重新打开后无半笔交易 |
| 响应丢失 | 提交后强制退出，使用同编号重试返回原回执，没有再次扣款 |
| 请求去重 | 顺序重复、12 个独立进程请求同编号，仅一次实际执行；不同内容复用编号返回冲突 |
| 竞争取款 | 独立进程竞争同一账户，余额不足时拒绝，不发生储蓄负余额 |
| 流水与回执 | 余额等于流水总变动，转账两条记录相抵；禁止更新和删除既有流水及回执 |
| 旧数据 | CRLF 文本、负余额期初记录、原文件保留；重复账号导致整批导入失败 |
| 容量与汇总 | 10,051 个账户，分页、搜索、类型筛选，以及超出浮点精确整数区间的金额汇总 |
| 接口 | 本地页面、请求编号、转账、回执、历史查询、冲突状态码及来源限制 |

测试会运行 `PRAGMA integrity_check`、`foreign_key_check` 并核对账务不变量。所有数据库使用临时目录。

## 浏览器检查

桌面与 390px 窄屏检查包括创建、存取款、转账、流水查询、回执展示、未结清余额的注销拦截与布局。

另外在浏览器中模拟 POST 已提交但响应丢失，确认待处理请求编号被保存；刷新页面后，使用原编号恢复，双方余额只变更一次。

## 限制

- 强制退出使用测试专用的 `_Exit` 故障点，不能代替物理断电、磁盘硬件故障或所有进程终止时序的覆盖。
- 尚未测量吞吐量和延迟，也不据此声称达到生产或研究生毕业项目水平。
- Windows 提供启动路径与编译参数入口，未在 Windows 实机验证。
- 不包含身份认证、攻击面评估、完整总账审计或分布式部署验证。

## 复现

```bash
python3 test_bank.py
```

这会构建专用测试程序并执行全部测试。若需运行 sanitizer 构建：

```bash
clang++ -std=c++17 -Wall -Wextra -Wpedantic -Werror -DBANK_TESTING -fsanitize=address,undefined -g main.cpp src/account.cpp src/database.cpp src/bank.cpp -lsqlite3 -o .build/bank-sanitized
BANK_TEST_EXE=.build/bank-sanitized python3 test_bank.py
```

请先创建 `.build` 目录。不要对实际账户数据库设置测试故障环境变量。
