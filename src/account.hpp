#pragma once
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>

namespace bank {
using Money = std::int64_t; // 金额统一保存为整数“分”。
constexpr Money MaxMoney = 9000000000000LL;
class Error : public std::runtime_error {
public:
    std::string code;
    explicit Error(const std::string& message, std::string category = "validation")
        : std::runtime_error(message), code(std::move(category)) {}
};
Money integer(const std::string& value);
std::string number(const std::string& value);
Money amount(const std::string& value, bool allowZero = false);
std::string money(Money value);
std::string quote(const std::string& value);
void requestId(const std::string& value);
Money checkedSum(Money left, Money right);

class Account {
    std::string number_;
protected:
    Money balance_;
public:
    Account(std::string id, Money balance) : number_(std::move(id)), balance_(balance) {}
    virtual ~Account() = default;
    const std::string& number() const { return number_; }
    Money balance() const { return balance_; }
    virtual void deposit(Money value);
    virtual const char* type() const = 0;
    virtual Money allowance() const { return 0; }
    virtual void withdraw(Money value) = 0;
};
class SavingAccount final : public Account {
public:
    using Account::Account;
    const char* type() const override { return "savings"; }
    void withdraw(Money value) override;
};
class CreditAccount final : public Account {
    Money available_;
public:
    CreditAccount(std::string id,Money balance,Money available=0):Account(std::move(id),balance),available_(available){}
    void deposit(Money value) override;
    const char* type() const override { return "credit"; }
    Money allowance() const override;
    void withdraw(Money value) override;
};
std::unique_ptr<Account> account(const std::string& id, const std::string& type, Money balance, Money available = 0);
std::string accountJson(const Account& value);
}
