#include "bank.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>

namespace bank {
namespace {
std::string envelope(const std::string& result, bool replayed) {
    return "{\"ok\":true,\"replayed\":" + std::string(replayed ? "true" : "false") + ",\"transaction\":" + result + "}";
}
void failpoint(const char* point) {
#ifdef BANK_TESTING
    const auto* crash = std::getenv("BANK_CRASHPOINT");
    if (crash && std::string(crash) == point) std::_Exit(86);
    const auto* fail = std::getenv("BANK_FAILPOINT");
    if (fail && std::string(fail) == point) throw Error("测试注入的故障，交易已回滚。", "test_failure");
#else
    (void)point;
#endif
}
void pageCheck(Money page) {
    if (page < 1 || page > 1000000000) throw Error("页码无效。");
}
std::string timestamp(Database& db) {
    Statement query(db, "SELECT strftime('%Y-%m-%dT%H:%M:%fZ','now')"); query.step(); return query.text(0);
}
}
std::unique_ptr<Account> Bank::get(const std::string& id) {
    Statement query(db_, "SELECT type,balance_cents FROM accounts WHERE number=? AND closed=0");
    query.bind(1, id);
    if (!query.step()) throw Error("该账户不存在或已注销。");
    return account(id, query.text(0), query.value(1));
}
void Bank::setBalance(const Account& value) {
    Statement update(db_, "UPDATE accounts SET balance_cents=? WHERE number=? AND closed=0");
    update.bind(1, value.balance()); update.bind(2, value.number()); update.step();
    if (sqlite3_changes(db_.handle()) != 1) throw Error("更新账户失败。", "storage");
}
void Bank::entry(const Request& request, const std::string& id, Money delta, Money balance,
                 const std::string& time, const std::string& other) {
    Statement insert(db_, "INSERT INTO ledger(request_id,account_number,kind,counterparty,delta_cents,balance_after,created_at) VALUES(?,?,?,NULLIF(?,''),?,?,?)");
    insert.bind(1, request.id); insert.bind(2, id); insert.bind(3, request.command); insert.bind(4, other);
    insert.bind(5, delta); insert.bind(6, balance); insert.bind(7, time); insert.step();
}
std::string Bank::replay(const std::string& id, const std::string& payload) {
    Statement query(db_, "SELECT payload,result_json FROM requests WHERE request_id=?"); query.bind(1,id);
    if (!query.step()) return "";
    if (query.text(0) != payload) throw Error("该请求编号已用于不同的操作，请核对交易内容。", "conflict");
    return envelope(query.text(1), true);
}
std::string Bank::initialize() {
    Statement query(db_, "SELECT EXISTS(SELECT 1 FROM accounts) OR EXISTS(SELECT 1 FROM requests)"); query.step();
    return std::string("{\"ok\":true,\"has_activity\":") + (query.value(0) ? "true}" : "false}");
}
std::string Bank::execute(const Request& request) {
    requestId(request.id); number(request.number);
    const auto& command = request.command;
    if (command != "create" && command != "deposit" && command != "withdraw" && command != "transfer" && command != "delete")
        throw Error("操作类型无效。");
    if (command == "create" && request.type != "savings" && request.type != "credit") throw Error("账户类型无效。");
    if ((command == "deposit" || command == "withdraw" || command == "transfer") && (request.cents <= 0 || request.cents > MaxMoney))
        throw Error("金额超出范围。");
    if (command == "transfer") {
        number(request.target);
        if (request.number == request.target) throw Error("转出和转入账户不能相同。");
    }
    const auto payload = command + "|" + request.number + "|" + request.target + "|" + request.type + "|" + std::to_string(request.cents);
    Transaction transaction(db_); // 先拿写锁，再查重和校验余额，避免读后写竞争。
    const auto previous = replay(request.id, payload);
    if (!previous.empty()) { transaction.commit(); return previous; }
    const auto time = timestamp(db_);
    std::unique_ptr<Account> source, destination;
    if (command == "create") {
        Statement exists(db_, "SELECT 1 FROM accounts WHERE number=?"); exists.bind(1,request.number);
        if (exists.step()) throw Error("该账号已存在或曾被注销，不能重复使用。");
        source = account(request.number, request.type, 0);
        Statement insert(db_, "INSERT INTO accounts(number,type,balance_cents,created_at) VALUES(?,?,0,?)");
        insert.bind(1,request.number); insert.bind(2,request.type); insert.bind(3,time); insert.step();
    } else {
        source = get(request.number);
        if (command == "deposit") { source->deposit(request.cents); setBalance(*source); }
        if (command == "withdraw") { source->withdraw(request.cents); setBalance(*source); }
        if (command == "transfer") {
            destination = get(request.target);
            if (request.cents > source->balance()) throw Error("转账仅能使用已有余额，不能使用透支额度。");
            source->withdraw(request.cents);
            setBalance(*source);
            failpoint("after_debit");
            destination->deposit(request.cents); // 收款方超限时，前面的扣款一并回滚。
            setBalance(*destination);
        }
        if (command == "delete") {
            if (source->balance() != 0) throw Error("请先结清余额或欠款，再注销账户。");
            Statement close(db_, "UPDATE accounts SET closed=1 WHERE number=?"); close.bind(1,request.number); close.step();
        }
    }
    std::string result = "{\"request_id\":" + quote(request.id) + ",\"kind\":" + quote(command) +
        ",\"number\":" + quote(request.number) + ",\"target\":" + quote(request.target) +
        ",\"amount\":" + quote(money(request.cents)) + ",\"balance\":" + quote(money(source->balance())) +
        ",\"target_balance\":" + (destination ? quote(money(destination->balance())) : "null") +
        ",\"created_at\":" + quote(time) + "}";
    Statement receipt(db_, "INSERT INTO requests(request_id,payload,result_json,created_at) VALUES(?,?,?,?)");
    receipt.bind(1,request.id); receipt.bind(2,payload); receipt.bind(3,result); receipt.bind(4,time); receipt.step();
    const Money delta = command == "deposit" ? request.cents : (command == "withdraw" || command == "transfer") ? -request.cents : 0;
    entry(request, request.number, delta, source->balance(), time, request.target);
    if (destination) entry(request, request.target, request.cents, destination->balance(), time, request.number);
    failpoint("before_commit");
    transaction.commit();
    failpoint("after_commit");
    return envelope(result, false);
}
std::string Bank::list(Money page, const std::string& query, const std::string& type) {
    pageCheck(page);
    if (query.size() > 12 || query.find_first_not_of("0123456789") != std::string::npos) throw Error("搜索内容须为最多 12 位数字。");
    if (type != "all" && type != "savings" && type != "credit") throw Error("账户筛选类型无效。");
    Transaction snapshot(db_, false);
    Money total=0, savings=0, credit=0, net=0, debt=0;
    { Statement summary(db_, "SELECT type,balance_cents FROM accounts WHERE closed=0");
      while (summary.step()) {
        ++total; if (summary.text(0) == "savings") ++savings; else ++credit;
        net = checkedSum(net, summary.value(1));
        if (summary.value(1) < 0) debt = checkedSum(debt, -summary.value(1));
      }
    }
    const std::string where = " FROM accounts WHERE closed=0 AND number LIKE ? AND (?='all' OR type=?)";
    const auto bindFilter = [&](Statement& statement) { statement.bind(1,"%"+query+"%"); statement.bind(2,type); statement.bind(3,type); };
    Money matched;
    { Statement count(db_, "SELECT count(*)"+where); bindFilter(count); count.step(); matched=count.value(0); }
    const auto pages = std::max<Money>(1,(matched+9)/10); page=std::min(page,pages);
    Statement rows(db_, "SELECT number,type,balance_cents"+where+" ORDER BY length(number),number LIMIT 10 OFFSET ?");
    bindFilter(rows); rows.bind(4,(page-1)*10);
    std::ostringstream out;
    out << "{\"total\":" << total << ",\"savings\":" << savings << ",\"credit\":" << credit
        << ",\"net\":" << quote(money(net)) << ",\"debt\":" << quote(money(debt)) << ",\"matched\":" << matched
        << ",\"page\":" << page << ",\"pages\":" << pages << ",\"accounts\":[";
    bool first = true;
    while (rows.step()) { if (!first) out << ','; first=false; out << accountJson(*account(rows.text(0), rows.text(1), rows.value(2))); }
    out << "]}"; snapshot.commit(); return out.str();
}
std::string Bank::history(Money page, const std::string& id) {
    pageCheck(page); if (!id.empty()) number(id);
    Transaction snapshot(db_,false);
    if (!id.empty()) {
        Statement exists(db_,"SELECT 1 FROM accounts WHERE number=?"); exists.bind(1,id);
        if (!exists.step()) throw Error("该账户不存在。");
    }
    const std::string where=" FROM ledger WHERE (?='' OR account_number=?)";
    Money total;
    { Statement count(db_,"SELECT count(*)"+where); count.bind(1,id);count.bind(2,id);count.step();total=count.value(0); }
    const auto pages=std::max<Money>(1,(total+9)/10);page=std::min(page,pages);
    Statement rows(db_,"SELECT id,request_id,account_number,kind,coalesce(counterparty,''),delta_cents,balance_after,created_at"+where+" ORDER BY id DESC LIMIT 10 OFFSET ?");
    rows.bind(1,id);rows.bind(2,id);rows.bind(3,(page-1)*10);
    std::ostringstream out;
    out << "{\"total\":" << total << ",\"page\":" << page << ",\"pages\":" << pages << ",\"entries\":[";
    bool first=true;
    while (rows.step()) {
        if (!first) out << ','; first=false;
        out << "{\"id\":" << quote(std::to_string(rows.value(0))) << ",\"request_id\":" << quote(rows.text(1))
            << ",\"number\":" << quote(rows.text(2)) << ",\"kind\":" << quote(rows.text(3)) << ",\"counterparty\":" << quote(rows.text(4))
            << ",\"delta\":" << quote(money(rows.value(5))) << ",\"balance_after\":" << quote(money(rows.value(6)))
            << ",\"created_at\":" << quote(rows.text(7)) << '}';
    }
    out << "]}";snapshot.commit();return out.str();
}
std::string Bank::receipt(const std::string& id) {
    requestId(id);Statement query(db_,"SELECT result_json FROM requests WHERE request_id=?");query.bind(1,id);
    return query.step() ? "{\"found\":true,\"transaction\":"+query.text(0)+"}" : "{\"found\":false}";
}
std::string Bank::show(const std::string& id) { return accountJson(*get(number(id))); }
std::string Bank::importLegacy(const std::string& path, const std::string& id) {
    requestId(id);
    std::ifstream input(path,std::ios::binary);std::string line;
    if (!input || !std::getline(input,line)) throw Error("无法读取旧版数据文件。");
    if (!line.empty() && line.back()=='\r') line.pop_back();
    if (line!="BANK_V2") throw Error("旧版文件格式错误，原文件未修改。");
    struct Record { std::string number,type; Money cents; };
    std::vector<Record> records;
    // 将全部内容纳入请求签名；同一编号导入不同内容会被拒绝。
    std::string payload="import|";
    while (std::getline(input,line)) {
        std::istringstream row(line);std::string n,type,text,extra;
        if (!(row>>n>>type>>text) || (row>>extra)) throw Error("旧版文件存在无效记录。");
        const bool negative=!text.empty()&&text.front()=='-';
        const auto value=integer(negative?text.substr(1):text);
        if(value>MaxMoney)throw Error("旧版余额超出范围。");
        const auto cents=negative?-value:value;
        account(number(n),type,cents);records.push_back({n,type,cents});
        payload+=n+"|"+type+"|"+std::to_string(cents)+";";
    }
    if(!input.eof())throw Error("读取旧版数据失败。");
    Transaction transaction(db_);
    const auto previous=replay(id,payload);if(!previous.empty()){transaction.commit();return previous;}
    {Statement count(db_,"SELECT (SELECT count(*) FROM accounts)+(SELECT count(*) FROM requests)");count.step();
     if(count.value(0)!=0)throw Error("只能向空数据库导入旧版文件，现有数据未修改。");}
    const auto time=timestamp(db_);
    const auto result="{\"request_id\":"+quote(id)+",\"kind\":\"import\",\"imported\":"+std::to_string(records.size())+",\"created_at\":"+quote(time)+"}";
    {Statement insert(db_,"INSERT INTO requests(request_id,payload,result_json,created_at) VALUES(?,?,?,?)");
     insert.bind(1,id);insert.bind(2,payload);insert.bind(3,result);insert.bind(4,time);insert.step();}
    const Request request{"import","","","",id,0};
    for(const auto& record:records){
        Statement insert(db_,"INSERT INTO accounts(number,type,balance_cents,created_at) VALUES(?,?,?,?)");
        insert.bind(1,record.number);insert.bind(2,record.type);insert.bind(3,record.cents);insert.bind(4,time);insert.step();
        entry(request,record.number,record.cents,record.cents,time);
    }
    failpoint("before_commit");transaction.commit();return envelope(result,false);
}
}
