#pragma once
#include "database.hpp"

namespace bank {
struct Request {
    std::string command, number, target, type, id;
    Money cents = 0;
};
class Bank {
    Database db_;
    std::unique_ptr<Account> get(const std::string& number);
    void setBalance(const Account& account);
    void entry(const Request& request, const std::string& id, Money delta, Money balance,
               const std::string& timestamp, const std::string& counterparty = "");
    std::string replay(const std::string& id, const std::string& payload);
public:
    explicit Bank(const std::string& path) : db_(path) {}
    std::string initialize();
    std::string execute(const Request& request);
    std::string list(Money page, const std::string& query, const std::string& type);
    std::string history(Money page, const std::string& number);
    std::string receipt(const std::string& id);
    std::string importLegacy(const std::string& path, const std::string& id);
    std::string show(const std::string& number);
};
}
