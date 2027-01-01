#pragma once
#include "database.hpp"
#include <algorithm>

namespace bank {
struct Request {
    std::string command, number, target, type, id;
    Money cents = 0;
    std::string owner, note;
};
struct Facility { Money limit=0,used=0,savings=0; Money available()const{return std::max<Money>(0,limit-used);} };
class Bank {
    Database db_;
    Facility facility(Money user);
    std::string facilityJson(Money user);
    void funding(const std::string& key,const std::string& request,const std::string& account,const std::string& kind,Money delta);
    void saveReceipt(const std::string& id,const std::string& payload,const std::string& result,const std::string& time);
    Money actor_ = 0;
    bool admin_ = true;
    void refreshActor();
    void authorize(const std::string& number);
    Money owner(const std::string& number);
    std::string visibleReceipt(const std::string& id, const std::string& original);
    std::string scoped(const std::string& prefix = "") const;
    Money validOwner(const std::string& id);

    std::unique_ptr<Account> get(const std::string& number);
    void setBalance(const Account& account);
    void entry(const Request& request, const std::string& id, Money delta, Money balance,
               const std::string& timestamp, const std::string& counterparty = "");
    std::string replay(const std::string& id, const std::string& payload);
public:
    explicit Bank(const std::string& path, const std::string& actor = "");
    std::string initialize();
    std::string execute(const Request& request);
    std::string list(Money page, const std::string& query, const std::string& type);
    std::string history(Money page, const std::string& number);
    std::string receipt(const std::string& id);
    std::string importLegacy(const std::string& path, const std::string& id);
    std::string show(const std::string& number);
    std::string facilities();
    std::string approve(const std::string& user,Money limit,const std::string& reason,const std::string& id);
    std::string reconciliation();
    std::string assign(const std::string& number, const std::string& user);
};
}
