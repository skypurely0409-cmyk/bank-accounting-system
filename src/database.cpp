#include "database.hpp"

namespace bank {
void Database::fail(int code) const {
    const auto base = code & 255;
    if (base == SQLITE_BUSY || base == SQLITE_LOCKED) throw Error("数据库正忙，请使用相同请求编号重试。", "busy");
    if (base == SQLITE_READONLY || base == SQLITE_FULL || base == SQLITE_IOERR)
        throw Error("数据库写入失败，请检查磁盘空间和权限；使用相同请求编号确认交易结果。", "storage");
    throw Error(std::string("数据库操作失败：") + sqlite3_errmsg(db_), "storage");
}
void Database::exec(const std::string& sql) {
    const auto result = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr);
    if (result != SQLITE_OK) fail(result);
}
Database::Database(const std::string& path) {
    const auto result = sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (result != SQLITE_OK) {
        if (db_) sqlite3_close(db_);
        db_ = nullptr;
        throw Error("无法打开 SQLite 数据库，请检查目录和访问权限。", "storage");
    }
    try {
        sqlite3_busy_timeout(db_, 5000);
        exec("PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL;");
        Money version;
        { Statement query(*this, "PRAGMA user_version"); query.step(); version = query.value(0); }
        Money app;
        { Statement query(*this, "PRAGMA application_id"); query.step(); app = query.value(0); }
        if (version != 0 && ((version != 1 && version != 2 && version != 3) || app != 1111576139))
            throw Error("数据库版本不受支持，请先备份并检查文件。", "storage");
        if (version == 0) {
            Transaction transaction(*this);
            // 获得写锁后重新检查，允许多个进程同时首次启动。
            { Statement query(*this, "PRAGMA user_version"); query.step(); version = query.value(0); }
            if (version == 0) {
                Statement tables(*this, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'");
                tables.step();
                if (tables.value(0) != 0) throw Error("该文件不是本系统数据库，原有数据未修改。", "storage");
                exec(R"SQL(
CREATE TABLE accounts(
 number TEXT PRIMARY KEY CHECK(length(number) BETWEEN 6 AND 12 AND number NOT GLOB '*[^0-9]*' AND substr(number,1,1) BETWEEN '1' AND '9'),
 type TEXT NOT NULL CHECK(type IN ('savings','credit')),
 balance_cents INTEGER NOT NULL CHECK(typeof(balance_cents)='integer' AND balance_cents BETWEEN -9000000000000 AND 9000000000000),
 closed INTEGER NOT NULL DEFAULT 0 CHECK(closed IN (0,1)),
 created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now')),
 CHECK(type='credit' OR balance_cents>=0), CHECK(closed=0 OR balance_cents=0)
);
CREATE TABLE requests(
 request_id TEXT PRIMARY KEY,
 payload TEXT NOT NULL,
 result_json TEXT NOT NULL,
 created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now'))
);
CREATE TABLE ledger(
 id INTEGER PRIMARY KEY,
 request_id TEXT NOT NULL REFERENCES requests(request_id),
 account_number TEXT NOT NULL REFERENCES accounts(number),
 kind TEXT NOT NULL CHECK(kind IN ('create','deposit','withdraw','transfer','delete','import')),
 counterparty TEXT REFERENCES accounts(number),
 delta_cents INTEGER NOT NULL CHECK(typeof(delta_cents)='integer'),
 balance_after INTEGER NOT NULL CHECK(typeof(balance_after)='integer' AND balance_after BETWEEN -9000000000000 AND 9000000000000),
 created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now')),
 UNIQUE(request_id,account_number)
);
CREATE INDEX ledger_account_id ON ledger(account_number,id DESC);
CREATE TRIGGER ledger_no_update BEFORE UPDATE ON ledger BEGIN SELECT RAISE(ABORT,'ledger is append-only'); END;
CREATE TRIGGER ledger_no_delete BEFORE DELETE ON ledger BEGIN SELECT RAISE(ABORT,'ledger is append-only'); END;
CREATE TRIGGER request_no_update BEFORE UPDATE ON requests BEGIN SELECT RAISE(ABORT,'receipts are immutable'); END;
CREATE TRIGGER request_no_delete BEFORE DELETE ON requests BEGIN SELECT RAISE(ABORT,'receipts are immutable'); END;
PRAGMA application_id=1111576139;
PRAGMA user_version=1;
)SQL");
            }
            transaction.commit();
        }
        { Statement query(*this, "PRAGMA user_version"); query.step(); version = query.value(0); }
        if (version == 1) {
            Transaction migration(*this);
            { Statement query(*this, "PRAGMA user_version"); query.step(); version = query.value(0); }
            if (version == 1) exec(R"SQL(
CREATE TABLE users(
 id INTEGER PRIMARY KEY,
 username TEXT NOT NULL UNIQUE,
 password_hash TEXT NOT NULL,
 role TEXT NOT NULL CHECK(role IN ('admin','user')),
 disabled INTEGER NOT NULL DEFAULT 0 CHECK(disabled IN (0,1)),
 auth_version INTEGER NOT NULL DEFAULT 1,
 created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now'))
);
ALTER TABLE accounts ADD COLUMN owner_id INTEGER REFERENCES users(id);
ALTER TABLE requests ADD COLUMN actor_id INTEGER REFERENCES users(id);
CREATE INDEX accounts_owner ON accounts(owner_id,closed);
CREATE TABLE sessions(
 token_hash TEXT PRIMARY KEY,
 user_id INTEGER NOT NULL REFERENCES users(id),
 auth_version INTEGER NOT NULL,
 csrf TEXT NOT NULL,
 created_at REAL NOT NULL,
 expires_at REAL NOT NULL,
 last_seen REAL NOT NULL
);
CREATE INDEX sessions_user ON sessions(user_id);
CREATE TABLE login_limits(key TEXT PRIMARY KEY,count INTEGER NOT NULL,started REAL NOT NULL);
CREATE TABLE auth_settings(key TEXT PRIMARY KEY,value TEXT NOT NULL);
CREATE TABLE account_assignments(
 id INTEGER PRIMARY KEY, account_number TEXT NOT NULL REFERENCES accounts(number),
 old_owner INTEGER REFERENCES users(id),new_owner INTEGER NOT NULL REFERENCES users(id),
 actor_id INTEGER REFERENCES users(id),created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now'))
);
PRAGMA user_version=2;
)SQL");
            migration.commit();
        }
        { Statement query(*this,"PRAGMA user_version");query.step();version=query.value(0); }
        if(version==2){
            Transaction migration(*this);
            {Statement query(*this,"PRAGMA user_version");query.step();version=query.value(0);}
            if(version==2)exec(R"SQL(
DROP TRIGGER ledger_no_update;
DROP TRIGGER ledger_no_delete;
ALTER TABLE ledger RENAME TO ledger_v2;
CREATE TABLE ledger(
 id INTEGER PRIMARY KEY,request_id TEXT NOT NULL REFERENCES requests(request_id),
 account_number TEXT NOT NULL REFERENCES accounts(number),
 kind TEXT NOT NULL CHECK(kind IN ('create','deposit','withdraw','transfer','delete','import','consume','repay','reclassify')),
 counterparty TEXT REFERENCES accounts(number),delta_cents INTEGER NOT NULL CHECK(typeof(delta_cents)='integer'),
 balance_after INTEGER NOT NULL CHECK(typeof(balance_after)='integer' AND balance_after BETWEEN -9000000000000 AND 9000000000000),
 created_at TEXT NOT NULL,memo TEXT NOT NULL DEFAULT '',UNIQUE(request_id,account_number)
);
INSERT INTO ledger(id,request_id,account_number,kind,counterparty,delta_cents,balance_after,created_at)
 SELECT id,request_id,account_number,kind,counterparty,delta_cents,balance_after,created_at FROM ledger_v2;
DROP TABLE ledger_v2;
CREATE INDEX ledger_account_id ON ledger(account_number,id DESC);
CREATE TRIGGER ledger_no_update BEFORE UPDATE ON ledger BEGIN SELECT RAISE(ABORT,'ledger is append-only'); END;
CREATE TRIGGER ledger_no_delete BEFORE DELETE ON ledger BEGIN SELECT RAISE(ABORT,'ledger is append-only'); END;
CREATE TABLE credit_facilities(
 user_id INTEGER PRIMARY KEY REFERENCES users(id),approved_limit INTEGER NOT NULL CHECK(typeof(approved_limit)='integer' AND approved_limit BETWEEN 0 AND 9000000000000)
);
CREATE TABLE limit_decisions(
 id INTEGER PRIMARY KEY,request_id TEXT NOT NULL UNIQUE REFERENCES requests(request_id),user_id INTEGER NOT NULL REFERENCES users(id),
 old_limit INTEGER NOT NULL,new_limit INTEGER NOT NULL,savings_snapshot INTEGER NOT NULL,debt_snapshot INTEGER NOT NULL,
 actor_id INTEGER REFERENCES users(id),reason TEXT NOT NULL,created_at TEXT NOT NULL
);
CREATE TRIGGER limit_no_update BEFORE UPDATE ON limit_decisions BEGIN SELECT RAISE(ABORT,'limit decisions are immutable'); END;
CREATE TRIGGER limit_no_delete BEFORE DELETE ON limit_decisions BEGIN SELECT RAISE(ABORT,'limit decisions are immutable'); END;
CREATE TABLE funding_events(
 event_key TEXT PRIMARY KEY,request_id TEXT REFERENCES requests(request_id),account_number TEXT REFERENCES accounts(number),
 kind TEXT NOT NULL CHECK(kind IN ('opening','import','cash_in','cash_out','purchase')),delta_cents INTEGER NOT NULL CHECK(typeof(delta_cents)='integer'),
 created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now'))
);
INSERT INTO funding_events(event_key,kind,delta_cents) SELECT 'v3-opening','opening',coalesce(sum(balance_cents),0) FROM accounts;
CREATE TRIGGER funding_no_update BEFORE UPDATE ON funding_events BEGIN SELECT RAISE(ABORT,'funding events are immutable'); END;
CREATE TRIGGER funding_no_delete BEFORE DELETE ON funding_events BEGIN SELECT RAISE(ABORT,'funding events are immutable'); END;
PRAGMA user_version=3;
)SQL");
            migration.commit();
        }
    } catch (...) { sqlite3_close(db_); db_ = nullptr; throw; }
}
Database::~Database() { if (db_) sqlite3_close(db_); }
Statement::Statement(Database& db, const std::string& sql) : db_(db) {
    const auto result = sqlite3_prepare_v2(db.handle(), sql.c_str(), -1, &statement_, nullptr);
    if (result != SQLITE_OK) { if (statement_) sqlite3_finalize(statement_); db_.fail(result); }
}
Statement::~Statement() { sqlite3_finalize(statement_); }
void Statement::bind(int index, const std::string& value) {
    const auto result = sqlite3_bind_text(statement_, index, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    if (result != SQLITE_OK) db_.fail(result);
}
void Statement::bind(int index, Money value) {
    const auto result = sqlite3_bind_int64(statement_, index, value);
    if (result != SQLITE_OK) db_.fail(result);
}
bool Statement::step() {
    const auto result = sqlite3_step(statement_);
    if (result == SQLITE_ROW) return true;
    if (result == SQLITE_DONE) return false;
    db_.fail(result);
}
std::string Statement::text(int index) const {
    const auto* text = sqlite3_column_text(statement_, index);
    return text ? reinterpret_cast<const char*>(text) : "";
}
Money Statement::value(int index) const { return sqlite3_column_int64(statement_, index); }
Transaction::Transaction(Database& db, bool write) : db_(db) { db_.exec(write ? "BEGIN IMMEDIATE" : "BEGIN"); }
Transaction::~Transaction() { if (active_) sqlite3_exec(db_.handle(), "ROLLBACK", nullptr, nullptr, nullptr); }
void Transaction::commit() { db_.exec("COMMIT"); active_ = false; }
}
