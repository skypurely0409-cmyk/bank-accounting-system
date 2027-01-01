# 银行账户管理系统 · Bank Account Manager

C++ 面向对象课程项目的交易基础版本：SQLite 持久化、原子转账、交易流水、持久化请求去重，以及中文网页界面。保留独立 C++ 控制台入口。

![界面预览](preview.png)

图中账号与金额仅为测试示例，交付包不包含这些账户数据。

## 第一阶段已实现

- 抽象基类 `Account` 与 `SavingAccount` / `CreditAccount` 派生类；通过虚函数执行不同的取款规则。
- SQLite 账户、请求回执、流水三张表。金额全部以 64 位整数“分”保存，单笔金额和单账户正余额上限均为 900 亿元。
- 开户、存款、取款、**转账**、注销、账号搜索、类型筛选、账户分页、全局 / 单账户流水分页和交易回执查询。
- **转账原子性**：扣款、入账、两条流水、交易回执一起提交，失败一起回滚。转账只能使用现有余额，不能使用信用透支额度。
- **持久化请求去重**：每次写操作必须携带请求编号。同编号、同业务内容返回原回执；同编号、不同业务内容被拒绝。
- 浏览器先保存请求编号再提交。响应丢失或服务异常时保留待确认记录；刷新页面后可使用原编号重试。恢复只会确认或执行原交易，不会再次执行已提交交易。
- 注销仅允许零余额，保留账户记录、流水与回执；注销后的账号不再重新分配。
- 无 1,000 账户的固定上限；已测试 10,051 个账户。实际容量受资源和性能限制。

## 启动

需要 **Python 3.9+、C++17 编译器、SQLite 3 的 C 开发头文件及链接库**。Python 标准库自带的 `sqlite3` 模块可用于测试，但不能替代 C++ 编译所需的开发库。

- **macOS**：本机已使用 Command Line Tools 提供的 `clang++`、`sqlite3.h` 和 `-lsqlite3` 编译验证。
- **Windows**：需要可用的 MinGW-w64 编译器与相同架构的 SQLite 开发库；如果使用动态库，确保相应 DLL 位于程序可搜索路径。已提供启动脚本，尚未在 Windows 实机验证。
- 不自动下载编译器或依赖，也不需要第三方 Python 包。

macOS 在项目目录运行：

```bash
python3 server.py --open
```

编译使用明确的源码清单，会忽略 macOS 在 U 盘生成的 `._*` 元数据文件。

也可双击 `start.command`；若缺少执行权限，先运行 `chmod +x start.command`。

Windows 双击 `start.bat`，或运行：

```bat
py -3 server.py --open
```

首次启动自动编译。浏览器访问 **http://127.0.0.1:8080**。需要保持启动窗口运行，按 `Ctrl+C` 关闭服务。端口占用时可使用 `--port 8088`。不要直接双击 `web/index.html` 进行交易。

可通过 `CXX` 选择编译器，通过 `SQLITE3_CFLAGS` 和 `SQLITE3_LDFLAGS` 指定头文件及库参数，例如：

```bash
SQLITE3_CFLAGS='-I/path/to/sqlite/include' SQLITE3_LDFLAGS='-L/path/to/sqlite/lib -lsqlite3' python3 server.py --open
```

请将整个文件夹一起复制，不能只复制 `main.cpp`：

```text
bank-accounting-system/
├── main.cpp              # 控制台与命令行 API 入口
├── src/
│   ├── account.hpp/.cpp  # 账户规则、多态、金额与输入校验
│   ├── database.hpp/.cpp # SQLite 连接、预处理语句、事务与表结构
│   └── bank.hpp/.cpp     # 转账、请求去重、流水和旧数据导入
├── server.py             # 本机 HTTP 桥接、编译和启动
├── web/index.html        # 页面、回执展示及待确认请求恢复
├── start.command / start.bat
├── test_bank.py
├── DESIGN.md
└── VALIDATION.md
```

## 数据与旧版迁移

默认数据库是 **`data/bank.sqlite3`**。升级前请关闭旧版服务或控制台程序。

- 如果首次启动时发现旧版 `data/accounts.db`，且新数据库尚无业务数据，会自动一次性导入。旧文件保持原样，每个旧账户生成一条期初导入流水。
- 也可手动指定：`python3 server.py --data data/bank.sqlite3 --legacy-data /path/to/accounts.db --open`。
- 导入仅支持此前的 `BANK_V2` 文本格式，只能导入空数据库。遇到重复账号或无效记录，整批导入回滚。
- 如果导入前进程中断，重新启动可以再次导入；如果已经提交，不会重复导入。
- 自定义数据库路径：`python3 server.py --data /path/to/bank.sqlite3 --open`。不要把旧文本文件直接当作 SQLite 数据库传给 `--data`。
- 备份时先关闭网页服务与控制台程序，然后复制整个 `data` 文件夹。拔出 U 盘前先关闭程序并安全弹出。
- `.build/` 为本机编译产物，换电脑或操作系统后可删除此文件夹重新编译；数据和编译产物不随源码上传。

## 信用账户规则

| 取款前的正余额 | 透支额度 |
| --- | --- |
| 不超过 10,000 元 | 5% |
| 超过 10,000 元，不超过 100,000 元 | 7.5% |
| 超过 100,000 元，不超过 200,000 元 | 10% |
| 超过 200,000 元 | 15% |

比例作用于全部正余额，额度向下取整到分。负余额时额度为零；存款影响下一次取款的额度。**转账不使用透支额度**。

## 控制台与命令行接口

```bash
g++ -std=c++17 -Wall -Wextra -Wpedantic main.cpp src/account.cpp src/database.cpp src/bank.cpp -lsqlite3 -o bank
./bank
```

Windows 将输出名改为 `bank.exe`。控制台默认保存到当前目录 `bank.sqlite3`；可用 `./bank data/bank.sqlite3` 指定路径，父目录须已存在。

自动化命令示例（每个新的写操作使用新的请求编号）：

```bash
./bank --api bank.sqlite3 create 123456 savings create-request-001
./bank --api bank.sqlite3 create 654321 credit create-request-002
./bank --api bank.sqlite3 deposit 123456 1000 deposit-request-001
./bank --api bank.sqlite3 transfer 123456 654321 100 transfer-request-001
./bank --api bank.sqlite3 receipt transfer-request-001
./bank --api bank.sqlite3 history 1 123456
```

最后两个命令分别查询持久化回执和某账户的第一页流水。用原编号再次执行相同转账，会返回 `replayed: true` 及原交易结果，余额不再改变。

请求去重只保证**相同请求编号**下的同一业务。换一个编号会被视为新交易。业务校验失败的操作会回滚，第一阶段不持久化失败回执；之后再次提交可能成功。查询不到回执只表示“当前没有已提交记录”，重试时仍应使用原编号。

## 测试

```bash
python3 test_bank.py
```

测试构建自动启用 `BANK_TESTING`；进程中断与故障钩子只在该构建中有效，正常服务构建不启用。测试使用独立临时数据库，不修改实际账户。

24 组测试覆盖金额精度、信用额度、转账守恒、重复请求、请求冲突、独立进程竞争、异常回滚、提交前中断恢复、提交后响应丢失、流水保护、迁移、10,051 个账户，以及 HTTP 接口。具体结果与边界见 [VALIDATION.md](VALIDATION.md)。

## 当前边界

这是第一阶段的本地工程基础，尚无登录认证、失败交易审计、完整双重记账、利息结算、在线备份或真实银行接入。

HTTP 服务仍串行处理请求，每个请求启动一个 C++ 子进程。数据库能够协调独立进程的写入，但尚未做高并发服务或性能基准测试；下一阶段再处理接口并发、负载和性能实验。账户统计仍需扫描活跃账户。

数据库持久化和请求去重依赖数据文件及回执被保留；不能据此声称具备分布式“恰好一次”执行能力。普通文件系统故障、拔盘、断电与设备损坏也不在已验证范围内。
