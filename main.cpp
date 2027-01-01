#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

using Money = std::int64_t; // 以“分”保存金额，避免浮点误差。
using Number = std::int64_t;
constexpr Money MaxMoney = 9000000000000LL;

Number integer(const std::string& value) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("请输入有效的正整数。");
    try { return std::stoll(value); }
    catch (const std::exception&) { throw std::runtime_error("输入的数值超出范围。"); }
}
Number accountNumber(const std::string& value) {
    if (value.size() < 6 || value.size() > 12 || value.front() == '0')
        throw std::runtime_error("账号须为 6–12 位数字，且不能以 0 开头。");
    return integer(value);
}
Money amount(const std::string& value) {
    auto dot = value.find('.');
    const auto whole = value.substr(0, dot);
    std::string fraction = dot == std::string::npos ? "" : value.substr(dot + 1);
    if (whole.empty() || (dot != std::string::npos && (fraction.empty() || fraction.size() > 2)) ||
        (!fraction.empty() && fraction.find_first_not_of("0123456789") != std::string::npos))
        throw std::runtime_error("金额须为正数，最多保留两位小数。");
    const auto units = integer(whole);
    if (units > MaxMoney / 100) throw std::runtime_error("金额超出范围。");
    while (fraction.size() < 2) fraction += '0';
    const Money cents = units * 100 + integer(fraction);
    if (cents <= 0 || cents > MaxMoney) throw std::runtime_error("金额须大于零，且不能超过 900 亿元。");
    return cents;
}
std::string money(Money cents) {
    std::ostringstream out;
    if (cents < 0) { out << '-'; cents = -cents; }
    out << cents / 100 << '.' << std::setw(2) << std::setfill('0') << cents % 100;
    return out.str();
}

class Account {
    Number number_;
protected:
    Money balance_;
public:
    explicit Account(Number number, Money balance = 0) : number_(number), balance_(balance) {}
    virtual ~Account() = default;
    Number number() const { return number_; }
    Money balance() const { return balance_; }
    void deposit(Money value) {
        if (value <= 0 || value > MaxMoney || balance_ > MaxMoney - value)
            throw std::runtime_error("存款金额无效或余额将超出上限。");
        balance_ += value;
    }
    virtual const char* type() const = 0;
    virtual Money allowance() const { return 0; }
    virtual void withdraw(Money value) = 0;
};
class SavingAccount final : public Account {
public:
    using Account::Account;
    const char* type() const override { return "savings"; }
    void withdraw(Money value) override {
        if (value <= 0 || value > balance_) throw std::runtime_error("储蓄账户余额不足，无法取款。");
        balance_ -= value;
    }
};
class CreditAccount final : public Account {
public:
    using Account::Account;
    const char* type() const override { return "credit"; }
    Money allowance() const override {
        const Money funds = std::max<Money>(0, balance_);
        const Money rate = funds <= 1000000 ? 500 : funds <= 10000000 ? 750 : funds <= 20000000 ? 1000 : 1500;
        return funds * rate / 10000; // 基点计算，额度向下取整到分。
    }
    void withdraw(Money value) override {
        if (value <= 0 || value > balance_ + allowance())
            throw std::runtime_error("可用余额及透支额度不足，无法取款。");
        balance_ -= value;
    }
};

class Bank {
    std::map<Number, std::unique_ptr<Account>> accounts_;
    std::filesystem::path path_;
    Account& get(Number number) const {
        auto found = accounts_.find(number);
        if (found == accounts_.end()) throw std::runtime_error("该账户不存在。");
        return *found->second;
    }
    void add(Number number, const std::string& type, Money balance) {
        if (accounts_.count(number)) throw std::runtime_error("该账号已存在。");
        if (type == "savings") accounts_.emplace(number, std::make_unique<SavingAccount>(number, balance));
        else if (type == "credit") accounts_.emplace(number, std::make_unique<CreditAccount>(number, balance));
        else throw std::runtime_error("账户类型无效。");
    }
    void load() {
        if (!std::filesystem::exists(path_)) return;
        std::ifstream input(path_, std::ios::binary);
        std::string line;
        const bool headerRead = input && static_cast<bool>(std::getline(input, line));
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!headerRead || line != "BANK_V2")
            throw std::runtime_error("数据文件不可读或格式错误，请先检查文件，原数据未改动。");
        while (std::getline(input, line)) {
            std::istringstream row(line);
            std::string number, type, centsText, extra;
            if (!(row >> number >> type >> centsText) || (row >> extra))
                throw std::runtime_error("数据文件存在无效记录。");
            const bool negative = !centsText.empty() && centsText.front() == '-';
            Money cents = integer(negative ? centsText.substr(1) : centsText);
            if (cents > MaxMoney || (negative && type == "savings"))
                throw std::runtime_error("数据文件余额无效。");
            if (negative) cents = -cents;
            add(accountNumber(number), type, cents);
        }
        if (!input.eof()) throw std::runtime_error("读取数据文件失败。");
    }
    // 临时文件写入成功后再替换正式文件，保存失败不报告成功。
    void save() const {
        auto temporary = path_;
        temporary += ".tmp";
        {
            std::ofstream output(temporary, std::ios::trunc | std::ios::binary);
            if (!output) throw std::runtime_error("无法写入数据文件，请检查文件夹权限。");
            output << "BANK_V2\n";
            for (const auto& entry : accounts_)
                output << entry.first << ' ' << entry.second->type() << ' ' << entry.second->balance() << '\n';
            output.flush();
            if (!output) throw std::runtime_error("保存失败，原数据未改动。");
            output.close();
            if (!output) throw std::runtime_error("关闭数据文件失败，原数据未改动。");
        }
#ifdef _WIN32
        if (!MoveFileExW(temporary.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("替换数据文件失败。");
#else
        std::filesystem::rename(temporary, path_);
#endif
    }
    static void jsonAccount(std::ostream& out, const Account& account) {
        out << "{\"number\":\"" << account.number() << "\",\"type\":\"" << account.type()
            << "\",\"balance\":\"" << money(account.balance()) << "\",\"allowance\":\""
            << money(account.allowance()) << "\",\"available\":\""
            << money(std::max<Money>(0, account.balance() + account.allowance())) << "\"}";
    }
public:
    explicit Bank(const std::filesystem::path& path) : path_(path) { load(); }
    void create(Number number, const std::string& type) { add(number, type, 0); save(); }
    void deposit(Number number, Money value) { get(number).deposit(value); save(); }
    void withdraw(Number number, Money value) { get(number).withdraw(value); save(); }
    void remove(Number number) {
        if (get(number).balance() != 0) throw std::runtime_error("请先结清余额或欠款，再删除账户。");
        accounts_.erase(number);
        save();
    }
    void show(Number number) const {
        const auto& account = get(number);
        std::cout << "账号：" << number << "\n类型：" << (std::string(account.type()) == "savings" ? "储蓄账户" : "信用账户")
                  << "\n余额：" << money(account.balance()) << "\n透支额度：" << money(account.allowance()) << '\n';
    }
    void list(std::size_t page, const std::string& query, const std::string& filter) const {
        std::vector<const Account*> matching;
        std::size_t savings = 0, credit = 0;
        long double net = 0, debt = 0;
        for (const auto& entry : accounts_) {
            const auto& account = *entry.second;
            net += account.balance();
            if (account.balance() < 0) debt -= account.balance();
            if (std::string(account.type()) == "savings") ++savings; else ++credit;
            if (std::to_string(account.number()).find(query) != std::string::npos &&
                (filter == "all" || filter == account.type())) matching.push_back(&account);
        }
        constexpr std::size_t pageSize = 10;
        const auto pages = std::max<std::size_t>(1, (matching.size() + pageSize - 1) / pageSize);
        page = std::min(std::max<std::size_t>(1, page), pages);
        std::cout << "{\"total\":" << accounts_.size() << ",\"savings\":" << savings
                  << ",\"credit\":" << credit << ",\"net\":\"" << std::fixed << std::setprecision(2)
                  << net / 100 << "\",\"debt\":\"" << debt / 100 << "\",\"matched\":" << matching.size()
                  << ",\"page\":" << page << ",\"pages\":" << pages << ",\"accounts\":[";
        const auto begin = (page - 1) * pageSize;
        const auto end = std::min(begin + pageSize, matching.size());
        for (auto i = begin; i < end; ++i) {
            if (i != begin) std::cout << ',';
            jsonAccount(std::cout, *matching[i]);
        }
        std::cout << "]}\n";
    }
};

std::string ask(const std::string& prompt) {
    std::cout << prompt;
    std::string value;
    if (!std::getline(std::cin, value)) throw std::runtime_error("输入结束。");
    return value;
}
int main(int argc, char* argv[]) {
    // Web 服务通过子进程命令调用；所有账户规则仍由 C++ 派生类执行。
    if (argc >= 2 && std::string(argv[1]) == "--api") {
        try {
            if (argc < 4) throw std::runtime_error("命令参数不完整。");
            Bank bank(argv[2]);
            const std::string command = argv[3];
            if (command == "list" && argc == 7) {
                const auto page = integer(argv[4]);
                if (page < 1 || page > 1000000000) throw std::runtime_error("页码无效。");
                if (std::string(argv[6]) != "all" && std::string(argv[6]) != "savings" && std::string(argv[6]) != "credit")
                    throw std::runtime_error("筛选类型无效。");
                bank.list(static_cast<std::size_t>(page), argv[5], argv[6]);
                return 0;
            }
            if (argc < 5) throw std::runtime_error("缺少账号。");
            const auto number = accountNumber(argv[4]);
            if (command == "create" && argc == 6) bank.create(number, argv[5]);
            else if (command == "deposit" && argc == 6) bank.deposit(number, amount(argv[5]));
            else if (command == "withdraw" && argc == 6) bank.withdraw(number, amount(argv[5]));
            else if (command == "delete" && argc == 5) bank.remove(number);
            else throw std::runtime_error("命令无效。");
            std::cout << "{\"ok\":true}\n";
            return 0;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    const std::filesystem::path data = argc == 2 ? argv[1] : "accounts.db";
    std::cout << "\n========== 银行账户管理系统 · C++ ==========\n";
    while (std::cin) {
        try {
            const auto choice = ask("\n1 创建账户  2 查询余额  3 存款  4 取款  5 删除账户  6 查询类型  0 退出\n请选择：");
            if (choice == "0") break;
            if (choice.size() != 1 || choice < "1" || choice > "6") throw std::runtime_error("请选择有效的菜单编号。");
            Bank bank(data); // 重新载入，保存失败的操作不会进入下一轮。
            if (choice == "1") {
                const auto type = ask("账户类型（1 储蓄 / 2 信用）：");
                if (type != "1" && type != "2") throw std::runtime_error("账户类型无效。");
                const auto number = accountNumber(ask("请输入 6–12 位账号："));
                bank.create(number, type == "1" ? "savings" : "credit");
            } else {
                const auto number = accountNumber(ask("请输入账号："));
                if (choice == "2" || choice == "6") { bank.show(number); continue; }
                if (choice == "3") bank.deposit(number, amount(ask("存款金额（元，最多两位小数）：")));
                if (choice == "4") bank.withdraw(number, amount(ask("取款金额（元，最多两位小数）：")));
                if (choice == "5") bank.remove(number);
            }
            std::cout << "操作成功，数据已保存。\n";
        } catch (const std::exception& error) { if (std::cin) std::cout << "提示：" << error.what() << '\n'; }
    }
    std::cout << "感谢使用，再见！\n";
}
