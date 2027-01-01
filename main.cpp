#include <algorithm>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace std;

constexpr size_t Maxcount = 1000;

// 按行读取，拒绝小数、溢出和多余字符；遇到 EOF 时正常返回。
bool readInt(const string& prompt, int& value) {
    string line;
    while (cout << prompt, getline(cin, line)) {
        istringstream input(line);
        if ((input >> value) && (input >> ws).eof()) {
            return true;
        }
        cout << "输入无效，请输入范围内的整数。" << endl;
    }
    return false;
}

class Account {
protected:
    int accountnumber;
    double balance = 0.0;

public:
    explicit Account(int number) : accountnumber(number) {}
    virtual ~Account() = default;

    static bool checknumber(int number) {
        return number >= 100000 && number <= 999999;
    }
    int getaccountnumber() const { return accountnumber; }
    double checkbalance() const { return balance; }

    void inputmoney(int income) {
        if (income <= 0) {
            cout << "存款金额必须大于零！" << endl;
            return;
        }
        balance += income;
        cout << "存入成功！您现在的余额为：" << balance << endl;
    }

    virtual void outputmoney(int outcome) = 0;
    virtual string accounttype() const = 0;
};

class SavingAccount : public Account {
public:
    explicit SavingAccount(int number) : Account(number) {}
    string accounttype() const override { return "储蓄账户"; }
    void outputmoney(int outcome) override {
        if (outcome <= 0) {
            cout << "取款金额必须大于零！" << endl;
        } else if (outcome > balance) {
            cout << "取款失败！请确保您账户内余额充足！" << endl;
        } else {
            balance -= outcome;
            cout << "取款成功！您目前的余额是：" << balance << endl;
        }
    }
};

class CreditAccount : public Account {
public:
    explicit CreditAccount(int number) : Account(number) {}
    string accounttype() const override { return "信用账户"; }

    // 每次取款使用当前余额计算额度，存款后立即生效。
    // 余额为负时额度为零，须先存款恢复可用余额。
    double creditmoney() const {
        const double funds = max(0.0, balance);
        if (funds <= 10000.0) return funds * 0.05;
        if (funds <= 100000.0) return funds * 0.075;
        if (funds <= 200000.0) return funds * 0.10;
        return funds * 0.15;
    }

    void outputmoney(int outcome) override {
        if (outcome <= 0) {
            cout << "取款金额必须大于零！" << endl;
        } else if (outcome > balance + creditmoney()) {
            cout << "您超出了您的透支范围，不能取款。" << endl;
        } else {
            balance -= outcome;
            cout << (balance < 0 ? "您已透支取款，余额为：" : "取款成功！余额为：")
                 << balance << endl;
        }
    }
};

class Bank {
    // 自动释放所有账户；通过基类指针调用派生类的虚函数。
    vector<unique_ptr<Account>> accounts;

    Account* findaccount(int number) const {
        for (const auto& account : accounts) {
            if (account->getaccountnumber() == number) return account.get();
        }
        return nullptr;
    }

    Account* askaccount() const {
        int number;
        if (!readInt("请输入您的账户号码（6位）：", number)) return nullptr;
        if (!Account::checknumber(number)) {
            cout << "账户号码必须是六位正整数！" << endl;
            return nullptr;
        }
        Account* account = findaccount(number);
        if (!account) cout << "该账户不存在，请检查后重新输入！" << endl;
        return account;
    }

public:
    void creatnewnumber() {
        if (accounts.size() >= Maxcount) {
            cout << "账户数量已达上限，无法创建新账户！" << endl;
            return;
        }
        int type, number;
        if (!readInt("请输入账户类型：1、储蓄账户 2、信用账户\n", type)) return;
        if (type != 1 && type != 2) {
            cout << "账户类型无效！" << endl;
            return;
        }
        if (!readInt("请输入您要创建的账户号码（6位）：", number)) return;
        if (!Account::checknumber(number)) {
            cout << "账户号码必须是六位正整数！" << endl;
            return;
        }
        if (findaccount(number)) {
            cout << "该账户已存在，请重新输入！" << endl;
            return;
        }
        if (type == 1) accounts.push_back(make_unique<SavingAccount>(number));
        else accounts.push_back(make_unique<CreditAccount>(number));
        cout << "账户创建成功！您的账户号码是：" << number << endl;
    }

    void deleteaccount() {
        Account* account = askaccount();
        if (!account) return;
        const auto position = find_if(accounts.begin(), accounts.end(),
            [account](const unique_ptr<Account>& item) { return item.get() == account; });
        accounts.erase(position);
        cout << "账户删除成功！" << endl;
    }

    void checkmoney() const {
        if (Account* account = askaccount()) {
            cout << "您的账户余额为：" << account->checkbalance() << endl;
        }
    }

    void takeinmoney() {
        Account* account = askaccount();
        int amount;
        if (account && readInt("请输入您要存入的金额（正整数）：", amount)) {
            account->inputmoney(amount);
        }
    }

    void takeoutmoney() {
        Account* account = askaccount();
        int amount;
        if (account && readInt("请输入您要取出的金额（正整数）：", amount)) {
            account->outputmoney(amount);
        }
    }

    void quesaccounttype() const {
        if (Account* account = askaccount()) {
            cout << "您的账户类型为：" << account->accounttype() << endl;
        }
    }
};

int main() {
    Bank bank;
    int choice;
    cout << fixed << setprecision(2);
    cout << "银行账户管理系统菜单：" << endl;
    while (readInt("1、创建账号 2、余额查询 3、存款 4、取款 5、删除账号 6、查询账户类型 0、退出程序\n", choice)) {
        switch (choice) {
            case 1: bank.creatnewnumber(); break;
            case 2: bank.checkmoney(); break;
            case 3: bank.takeinmoney(); break;
            case 4: bank.takeoutmoney(); break;
            case 5: bank.deleteaccount(); break;
            case 6: bank.quesaccounttype(); break;
            case 0:
                cout << "感谢使用本系统！再见！" << endl;
                return 0;
            default: cout << "无效操作，请重新选择服务类型。" << endl;
        }
    }
    cout << "\n输入结束，程序已退出。" << endl;
    return 0;
}
