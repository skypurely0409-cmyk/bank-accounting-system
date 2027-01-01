#include "account.hpp"
#include <algorithm>
#include <iomanip>
#include <limits>
#include <sstream>

namespace bank {
Money integer(const std::string& value) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw Error("请输入有效的非负整数。");
    try { return std::stoll(value); }
    catch (const std::exception&) { throw Error("输入数值超出范围。"); }
}
std::string number(const std::string& value) {
    if (value.size() < 6 || value.size() > 12 || value.front() == '0')
        throw Error("账号须为 6–12 位数字，且不能以 0 开头。");
    integer(value);
    return value;
}
Money amount(const std::string& value) {
    const auto dot = value.find('.');
    const auto whole = value.substr(0, dot);
    std::string fraction = dot == std::string::npos ? "" : value.substr(dot + 1);
    if (whole.empty() || (dot != std::string::npos && (fraction.empty() || fraction.size() > 2)) ||
        fraction.find_first_not_of("0123456789") != std::string::npos)
        throw Error("金额须为正数，最多保留两位小数。");
    const auto units = integer(whole);
    if (units > MaxMoney / 100) throw Error("金额超出范围。");
    while (fraction.size() < 2) fraction += '0';
    const auto cents = units * 100 + integer(fraction);
    if (cents <= 0 || cents > MaxMoney) throw Error("金额须大于零，且不能超过 900 亿元。");
    return cents;
}
Money checkedSum(Money left, Money right) {
    if ((right > 0 && left > std::numeric_limits<Money>::max() - right) ||
        (right < 0 && left < std::numeric_limits<Money>::min() - right))
        throw Error("汇总金额超出 64 位整数范围。", "capacity");
    return left + right;
}
std::string money(Money value) {
    // 兼容负数最小值，避免对 INT64_MIN 直接取负。
    const auto magnitude = value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1 : static_cast<std::uint64_t>(value);
    std::ostringstream out;
    if (value < 0) out << '-';
    out << magnitude / 100 << '.' << std::setw(2) << std::setfill('0') << magnitude % 100;
    return out.str();
}
std::string quote(const std::string& value) {
    std::ostringstream out;
    out << '"';
    for (unsigned char ch : value) {
        if (ch == '"' || ch == '\\') out << '\\' << static_cast<char>(ch);
        else if (ch < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(ch) << std::dec;
        else out << static_cast<char>(ch);
    }
    out << '"';
    return out.str();
}
void requestId(const std::string& value) {
    if (value.size() < 8 || value.size() > 80 ||
        value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos)
        throw Error("请求编号须为 8–80 位字母、数字、短横线或下划线。");
}
void Account::deposit(Money value) {
    if (value <= 0 || value > MaxMoney || balance_ > MaxMoney - value)
        throw Error("存款金额无效或余额将超出上限。");
    balance_ += value;
}
void SavingAccount::withdraw(Money value) {
    if (value <= 0 || value > balance_) throw Error("储蓄账户余额不足，无法取款。");
    balance_ -= value;
}
Money CreditAccount::allowance() const {
    const auto funds = std::max<Money>(0, balance_);
    const Money rate = funds <= 1000000 ? 500 : funds <= 10000000 ? 750 : funds <= 20000000 ? 1000 : 1500;
    return funds * rate / 10000; // 基点计算，额度向下取整到分。
}
void CreditAccount::withdraw(Money value) {
    if (value <= 0 || value > balance_ + allowance()) throw Error("可用余额及透支额度不足，无法取款。");
    balance_ -= value;
}
std::unique_ptr<Account> account(const std::string& id, const std::string& type, Money balance) {
    if (balance < -MaxMoney || balance > MaxMoney || (type == "savings" && balance < 0))
        throw Error("账户余额无效。");
    if (type == "savings") return std::make_unique<SavingAccount>(id, balance);
    if (type == "credit") return std::make_unique<CreditAccount>(id, balance);
    throw Error("账户类型无效。");
}
std::string accountJson(const Account& value) {
    return "{\"number\":" + quote(value.number()) + ",\"type\":" + quote(value.type()) +
        ",\"balance\":" + quote(money(value.balance())) + ",\"allowance\":" + quote(money(value.allowance())) +
        ",\"available\":" + quote(money(std::max<Money>(0, value.balance() + value.allowance()))) + "}";
}
}
