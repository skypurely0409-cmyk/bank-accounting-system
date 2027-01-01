#pragma once
#include "account.hpp"
#include <sqlite3.h>

namespace bank {
class Database {
    sqlite3* db_ = nullptr;
public:
    explicit Database(const std::string& path);
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    sqlite3* handle() const { return db_; }
    void exec(const std::string& sql);
    [[noreturn]] void fail(int code) const;
};
class Statement {
    Database& db_;
    sqlite3_stmt* statement_ = nullptr;
public:
    Statement(Database& db, const std::string& sql);
    ~Statement();
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    void bind(int index, const std::string& value);
    void bind(int index, Money value);
    bool step();
    std::string text(int index) const;
    Money value(int index) const;
};
class Transaction {
    Database& db_;
    bool active_ = true;
public:
    explicit Transaction(Database& db, bool write = true);
    ~Transaction();
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    void commit();
};
}
