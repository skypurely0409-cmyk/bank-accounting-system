#include "bank.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>
#include <map>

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
Bank::Bank(const std::string& path, const std::string& actor) : db_(path) {
    if (actor.empty()) return; // 仅用于拥有本地文件权限的维护 CLI。
    actor_ = integer(actor);
    if(actor_<=0)throw Error("登录身份无效。", "unauthenticated");
    refreshActor();
}
void Bank::refreshActor() {
    if(!actor_)return;
    Statement user(db_, "SELECT role FROM users WHERE id=? AND disabled=0"); user.bind(1,actor_);
    if (!user.step()) throw Error("登录已失效，请重新登录。", "unauthenticated");
    admin_ = user.text(0) == "admin";
}
std::string Bank::scoped(const std::string& prefix) const {
    return admin_ ? "" : " AND "+prefix+"owner_id="+std::to_string(actor_);
}
Money Bank::owner(const std::string& id) {
    Statement query(db_,"SELECT coalesce(owner_id,0) FROM accounts WHERE number=?");query.bind(1,id);
    if(!query.step())throw Error("该账户不存在。", "forbidden");
    return query.value(0);
}
void Bank::authorize(const std::string& id) {
    if(!admin_ && owner(id)!=actor_)throw Error("无权操作或查看该账户。", "forbidden");
}
Money Bank::validOwner(const std::string& id) {
    const auto value=integer(id);
    Statement query(db_,"SELECT 1 FROM users WHERE id=? AND disabled=0");query.bind(1,value);
    if(!query.step())throw Error("归属用户不存在或已停用。");
    return value;
}
std::string Bank::visibleReceipt(const std::string& id,const std::string& original) {
    if(admin_)return original;
    {Statement count(db_,"SELECT count(*),coalesce(sum(CASE WHEN a.owner_id=? THEN 1 ELSE 0 END),0) FROM ledger l JOIN accounts a ON a.number=l.account_number WHERE l.request_id=?");
     count.bind(1,actor_);count.bind(2,id);count.step();if(count.value(0)>0 && count.value(0)==count.value(1))return original;}
    {Statement decision(db_,"SELECT 1 FROM limit_decisions WHERE request_id=? AND user_id=?");decision.bind(1,id);decision.bind(2,actor_);if(decision.step())return original;}
    Statement rows(db_,"SELECT l.kind,l.account_number,coalesce(l.counterparty,''),l.delta_cents,l.balance_after,l.created_at FROM ledger l JOIN accounts a ON a.number=l.account_number WHERE l.request_id=? AND a.owner_id=? ORDER BY l.id");
    rows.bind(1,id);rows.bind(2,actor_);
    if(!rows.step())throw Error("无权查看该交易回执。", "forbidden");
    const auto kind=rows.text(0), own=rows.text(1), other=rows.text(2), time=rows.text(5);
    const auto delta=rows.value(3), ownBalance=rows.value(4);
    if(kind=="import")return "{\"request_id\":"+quote(id)+",\"kind\":\"import\",\"created_at\":"+quote(time)+"}";
    std::string source=own,target="",sourceBalance=quote(money(ownBalance)),targetBalance="null";
    if(kind=="transfer"){
        const bool incoming=delta>0;
        source=incoming?other:own;target=incoming?own:other;
        sourceBalance=incoming?"null":quote(money(ownBalance));targetBalance=incoming?quote(money(ownBalance)):"null";
        if(owner(other)==actor_){
            Statement peer(db_,"SELECT balance_after FROM ledger WHERE request_id=? AND account_number=?");peer.bind(1,id);peer.bind(2,other);
            if(peer.step()){if(incoming)sourceBalance=quote(money(peer.value(0)));else targetBalance=quote(money(peer.value(0)));}
        }
    }
    return "{\"request_id\":"+quote(id)+",\"kind\":"+quote(kind)+",\"number\":"+quote(source)+",\"target\":"+quote(target)+
        ",\"amount\":"+quote(money(delta<0?-delta:delta))+",\"balance\":"+sourceBalance+",\"target_balance\":"+targetBalance+",\"created_at\":"+quote(time)+"}";
}
std::unique_ptr<Account> Bank::get(const std::string& id) {
    Statement query(db_, "SELECT type,balance_cents,coalesce(owner_id,0) FROM accounts WHERE number=? AND closed=0");
    query.bind(1, id);
    if (!query.step()) throw Error("该账户不存在或已注销。");
    return account(id, query.text(0), query.value(1),query.text(0)=="credit"?facility(query.value(2)).available():0);
}
void Bank::setBalance(const Account& value) {
    Statement update(db_, "UPDATE accounts SET balance_cents=? WHERE number=? AND closed=0");
    update.bind(1, value.balance()); update.bind(2, value.number()); update.step();
    if (sqlite3_changes(db_.handle()) != 1) throw Error("更新账户失败。", "storage");
}
void Bank::entry(const Request& request, const std::string& id, Money delta, Money balance,
                 const std::string& time, const std::string& other) {
    Statement insert(db_, "INSERT INTO ledger(request_id,account_number,kind,counterparty,delta_cents,balance_after,created_at,memo) VALUES(?,?,?,NULLIF(?,''),?,?,?,?)");
    insert.bind(1, request.id); insert.bind(2, id); insert.bind(3, request.command); insert.bind(4, other);
    insert.bind(5, delta); insert.bind(6, balance); insert.bind(7, time);insert.bind(8,request.note); insert.step();
}
std::string Bank::replay(const std::string& id, const std::string& payload) {
    Statement query(db_, "SELECT payload,result_json,coalesce(actor_id,0) FROM requests WHERE request_id=?"); query.bind(1,id);
    if (!query.step()) return "";
    if (!admin_ && query.value(2) != actor_) throw Error("无权重试该请求。", "forbidden");
    if (query.text(0) != payload) throw Error("该请求编号已用于不同的操作，请核对交易内容。", "conflict");
    return envelope(visibleReceipt(id,query.text(1)), true);
}
std::string Bank::initialize() {
    Statement query(db_, "SELECT EXISTS(SELECT 1 FROM accounts) OR EXISTS(SELECT 1 FROM requests)"); query.step();
    return std::string("{\"ok\":true,\"has_activity\":") + (query.value(0) ? "true}" : "false}");
}
std::string Bank::execute(const Request& request) {
    requestId(request.id);number(request.number);
    const auto& command=request.command;
    const bool paired=command=="transfer"||command=="repay"||command=="reclassify";
    const bool financial=paired||command=="deposit"||command=="withdraw"||command=="consume";
    if(!financial&&command!="create"&&command!="delete")throw Error("操作类型无效。");
    if(command=="create"&&request.type!="savings"&&request.type!="credit")throw Error("账户类型无效。");
    if(financial&&(request.cents<=0||request.cents>MaxMoney))throw Error("金额超出范围。");
    if(paired){number(request.target);if(request.number==request.target)throw Error("转出和转入账户不能相同。");}
    if(command=="consume"&&(request.note.size()<2||request.note.size()>240))throw Error("请填写 2–80 个字符的商户或消费说明。");
    for(unsigned char ch:request.note)if(ch<32)throw Error("业务说明不能包含控制字符。");
    const auto payload=command+"|"+request.number+"|"+request.target+"|"+request.type+"|"+std::to_string(request.cents)+
        (request.owner.empty()?"":"|owner="+request.owner)+(request.note.empty()?"":"|note="+request.note);
    Transaction transaction(db_);refreshActor();
    if(command!="create")authorize(request.number);
    else if(!admin_){Statement existing(db_,"SELECT 1 FROM accounts WHERE number=?");existing.bind(1,request.number);if(existing.step())authorize(request.number);}
    if(!request.owner.empty()&&!admin_&&integer(request.owner)!=actor_)throw Error("不能为其他用户创建账户。","forbidden");
    const auto previous=replay(request.id,payload);
    if(!previous.empty()){transaction.commit();return previous;}
    if((command=="deposit"||command=="withdraw"||command=="reclassify")&&!admin_)
        throw Error("柜面现金业务和旧余额转存仅由管理员处理。","forbidden");
    const auto time=timestamp(db_);
    std::unique_ptr<Account> source,destination;
    if(command=="create"){
        Statement exists(db_,"SELECT 1 FROM accounts WHERE number=?");exists.bind(1,request.number);
        if(exists.step())throw Error("该账号已存在或曾被注销，不能重复使用。");
        source=account(request.number,request.type,0);
        const auto assigned=request.owner.empty()?actor_:validOwner(request.owner);
        Statement insert(db_,"INSERT INTO accounts(number,type,balance_cents,created_at,owner_id) VALUES(?,?,0,?,NULLIF(?,0))");
        insert.bind(1,request.number);insert.bind(2,request.type);insert.bind(3,time);insert.bind(4,assigned);insert.step();
    }else{
        source=get(request.number);
        const std::string sourceType=source->type();
        if(command=="deposit"||command=="withdraw"){
            if(sourceType!="savings")throw Error("信用账户不办理存取款，请使用消费或还款业务。");
            if(command=="deposit")source->deposit(request.cents);else source->withdraw(request.cents);
            setBalance(*source);
        }
        if(command=="consume"){
            if(sourceType!="credit")throw Error("消费业务须选择信用账户。");
            const auto uid=owner(request.number);
            if(!uid)throw Error("请先分配账户归属并审批用户授信额度。");
            validOwner(std::to_string(uid));
            source->withdraw(request.cents);setBalance(*source);
        }
        if(paired){
            destination=get(request.target);
            const std::string destinationType=destination->type();
            if(command=="transfer"&&(sourceType!="savings"||destinationType!="savings"))
                throw Error("普通转账仅限储蓄账户；向信用账户付款请使用还款业务。");
            if(command=="repay"){
                if(sourceType!="savings"||destinationType!="credit")throw Error("还款须从储蓄账户转入信用账户。");
                if(!owner(request.number)||owner(request.number)!=owner(request.target))throw Error("只能从同一用户的储蓄账户还款。");
                if(destination->balance()>0)throw Error("信用账户存在旧版正余额，请先由管理员转存。");
                if(request.cents>-destination->balance())throw Error("还款不得超过当前欠款，不支持溢缴款。");
            }
            if(command=="reclassify"){
                if(sourceType!="credit"||destinationType!="savings"||source->balance()<=0||request.cents!=source->balance())
                    throw Error("须将信用账户的全部旧版正余额一次性转存到储蓄账户。");
                if(!owner(request.number)||owner(request.number)!=owner(request.target))throw Error("旧余额只能转存至同一用户的储蓄账户。");
                // 仅处理明确确认的旧余额，转入成功前不会提交清零。
                source=account(request.number,"credit",0);
            }else source->withdraw(request.cents);
            setBalance(*source);failpoint("after_debit");
            destination->deposit(request.cents);setBalance(*destination);
        }
        if(command=="delete"){
            if(source->balance()!=0)throw Error("请先结清余额或欠款，再注销账户。");
            Statement close(db_,"UPDATE accounts SET closed=1 WHERE number=?");close.bind(1,request.number);close.step();
        }
    }
    const auto result="{\"request_id\":"+quote(request.id)+",\"kind\":"+quote(command)+",\"number\":"+quote(request.number)+
        ",\"target\":"+quote(request.target)+",\"amount\":"+quote(money(request.cents))+",\"balance\":"+quote(money(source->balance()))+
        ",\"account_type\":"+quote(source->type())+",\"target_type\":"+(destination?quote(destination->type()):"null")+
        ",\"target_balance\":"+(destination?quote(money(destination->balance())):"null")+",\"note\":"+quote(request.note)+",\"created_at\":"+quote(time)+"}";
    saveReceipt(request.id,payload,result,time);
    const Money delta=command=="deposit"?request.cents:financial?-request.cents:0;
    entry(request,request.number,delta,source->balance(),time,request.target);
    if(destination)entry(request,request.target,request.cents,destination->balance(),time,request.number);
    if(command=="deposit"||command=="withdraw"||command=="consume")
        funding(request.id,request.id,request.number,command=="deposit"?"cash_in":command=="withdraw"?"cash_out":"purchase",delta);
    failpoint("before_commit");const auto visible=visibleReceipt(request.id,result);transaction.commit();failpoint("after_commit");
    return envelope(visible,false);
}
std::string Bank::list(Money page, const std::string& query, const std::string& type) {
    pageCheck(page);
    if (query.size() > 12 || query.find_first_not_of("0123456789") != std::string::npos) throw Error("搜索内容须为最多 12 位数字。");
    if (type != "all" && type != "savings" && type != "credit") throw Error("账户筛选类型无效。");
    Transaction snapshot(db_, false);
    refreshActor();
    Money total=0, savings=0, credit=0, net=0, debt=0,savingsFunds=0,legacyFunds=0,limits=0,available=0;
    { Statement summary(db_, "SELECT type,balance_cents FROM accounts WHERE closed=0"+scoped());
      while (summary.step()) {
        ++total; if (summary.text(0) == "savings") ++savings; else ++credit;
        net = checkedSum(net, summary.value(1));
        if(summary.text(0)=="savings")savingsFunds=checkedSum(savingsFunds,summary.value(1));
        else if(summary.value(1)>0)legacyFunds=checkedSum(legacyFunds,summary.value(1));
        if (summary.value(1) < 0) debt = checkedSum(debt, -summary.value(1));
      }
    }
    {Statement users(db_,"SELECT id FROM users WHERE 1=1"+(admin_?std::string(""):" AND id="+std::to_string(actor_)));
     while(users.step()){const auto state=facility(users.value(0));limits=checkedSum(limits,state.limit);available=checkedSum(available,state.available());}}
    const std::string where = " FROM accounts WHERE closed=0 AND number LIKE ? AND (?='all' OR type=?)"+scoped();
    const auto bindFilter = [&](Statement& statement) { statement.bind(1,"%"+query+"%"); statement.bind(2,type); statement.bind(3,type); };
    Money matched;
    { Statement count(db_, "SELECT count(*)"+where); bindFilter(count); count.step(); matched=count.value(0); }
    const auto pages = std::max<Money>(1,(matched+9)/10); page=std::min(page,pages);
    Statement rows(db_, "SELECT number,type,balance_cents,coalesce(owner_id,0),coalesce((SELECT username FROM users WHERE users.id=accounts.owner_id),'未分配')"+where+" ORDER BY length(number),number LIMIT 10 OFFSET ?");
    bindFilter(rows); rows.bind(4,(page-1)*10);
    std::ostringstream out;
    out << "{\"total\":" << total << ",\"savings\":" << savings << ",\"credit\":" << credit
        << ",\"savings_funds\":"<<quote(money(savingsFunds))<<",\"legacy_funds\":"<<quote(money(legacyFunds))<<",\"approved_limit\":"<<quote(money(limits))<<",\"credit_available\":"<<quote(money(available))<< ",\"net\":" << quote(money(net)) << ",\"debt\":" << quote(money(debt)) << ",\"matched\":" << matched
        << ",\"page\":" << page << ",\"pages\":" << pages << ",\"accounts\":[";
    bool first = true;
    while (rows.step()) { if (!first) out << ','; first=false; auto json=accountJson(*account(rows.text(0), rows.text(1), rows.value(2),rows.text(1)=="credit"?facility(rows.value(3)).available():0));json.pop_back();
        out << json << ",\"owner_id\":" << (rows.value(3)?quote(std::to_string(rows.value(3))):"null") << ",\"owner_username\":" << quote(rows.text(4)) << '}'; }
    out << "]}"; snapshot.commit(); return out.str();
}
std::string Bank::history(Money page, const std::string& id) {
    pageCheck(page);
    Transaction snapshot(db_,false);refreshActor();
    if (!id.empty()) {number(id);authorize(id);}
    if (!id.empty()) {
        Statement exists(db_,"SELECT 1 FROM accounts WHERE number=?"); exists.bind(1,id);
        if (!exists.step()) throw Error("该账户不存在。");
    }
    const std::string where=" FROM ledger WHERE (?='' OR account_number=?)"+(admin_?"":" AND account_number IN (SELECT number FROM accounts WHERE owner_id="+std::to_string(actor_)+")");
    Money total;
    { Statement count(db_,"SELECT count(*)"+where); count.bind(1,id);count.bind(2,id);count.step();total=count.value(0); }
    const auto pages=std::max<Money>(1,(total+9)/10);page=std::min(page,pages);
    Statement rows(db_,"SELECT id,request_id,account_number,kind,coalesce(counterparty,''),delta_cents,balance_after,created_at,memo,(SELECT type FROM accounts WHERE number=ledger.account_number)"+where+" ORDER BY id DESC LIMIT 10 OFFSET ?");
    rows.bind(1,id);rows.bind(2,id);rows.bind(3,(page-1)*10);
    std::ostringstream out;
    out << "{\"total\":" << total << ",\"page\":" << page << ",\"pages\":" << pages << ",\"entries\":[";
    bool first=true;
    while (rows.step()) {
        if (!first) out << ','; first=false;
        out << "{\"id\":" << quote(std::to_string(rows.value(0))) << ",\"request_id\":" << quote(rows.text(1))
            << ",\"number\":" << quote(rows.text(2)) << ",\"kind\":" << quote(rows.text(3)) << ",\"counterparty\":" << quote(rows.text(4))
            << ",\"delta\":" << quote(money(rows.value(5))) << ",\"balance_after\":" << quote(money(rows.value(6)))
            << ",\"memo\":"<<quote(rows.text(8))<<",\"account_type\":"<<quote(rows.text(9))<< ",\"created_at\":" << quote(rows.text(7)) << '}';
    }
    out << "]}";snapshot.commit();return out.str();
}
std::string Bank::receipt(const std::string& id) {
    requestId(id);Transaction snapshot(db_,false);refreshActor();
    Statement query(db_,"SELECT result_json FROM requests WHERE request_id=?");query.bind(1,id);
    const auto result=query.step()?"{\"found\":true,\"transaction\":"+visibleReceipt(id,query.text(0))+"}":"{\"found\":false}";
    snapshot.commit();return result;
}
std::string Bank::show(const std::string& id) {
    Transaction snapshot(db_,false);refreshActor();authorize(id);
    const auto result=accountJson(*get(number(id)));snapshot.commit();return result;
}
std::string Bank::importLegacy(const std::string& path, const std::string& id) {
    if(!admin_)throw Error("仅管理员可以导入旧数据。", "forbidden");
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
    const Request request{"import","","","",id,0,"",""};
    for(const auto& record:records){
        Statement insert(db_,"INSERT INTO accounts(number,type,balance_cents,created_at) VALUES(?,?,?,?)");
        insert.bind(1,record.number);insert.bind(2,record.type);insert.bind(3,record.cents);insert.bind(4,time);insert.step();
        entry(request,record.number,record.cents,record.cents,time);
        funding(id+"|"+record.number,id,record.number,"import",record.cents);
    }
    failpoint("before_commit");transaction.commit();return envelope(result,false);
}
std::string Bank::assign(const std::string& id,const std::string& user) {
    number(id);Transaction transaction(db_);refreshActor();
    if(!admin_)throw Error("仅管理员可以分配账户。", "forbidden");
    const auto next=validOwner(user),previous=owner(id);
    if(previous!=0 && next!=previous && get(id)->balance()!=0)throw Error("请先结清余额或欠款，再变更账户归属。");
    if(next!=previous){
        Statement update(db_,"UPDATE accounts SET owner_id=? WHERE number=?");update.bind(1,next);update.bind(2,id);update.step();
        Statement audit(db_,"INSERT INTO account_assignments(account_number,old_owner,new_owner,actor_id) VALUES(?,NULLIF(?,0),?,NULLIF(?,0))");
        audit.bind(1,id);audit.bind(2,previous);audit.bind(3,next);audit.bind(4,actor_);audit.step();
    }
    transaction.commit();return "{\"ok\":true}";
}

Facility Bank::facility(Money user) {
    Facility result;
    if(user<=0)return result;
    {Statement limit(db_,"SELECT approved_limit FROM credit_facilities WHERE user_id=?");limit.bind(1,user);if(limit.step())result.limit=limit.value(0);}
    Statement accounts(db_,"SELECT type,balance_cents FROM accounts WHERE owner_id=? AND closed=0");accounts.bind(1,user);
    while(accounts.step()){
        if(accounts.text(0)=="savings")result.savings=checkedSum(result.savings,accounts.value(1));
        else if(accounts.value(1)<0)result.used=checkedSum(result.used,-accounts.value(1));
    }
    return result;
}
std::string Bank::facilityJson(Money user) {
    const auto value=facility(user);
    Statement name(db_,"SELECT username,disabled FROM users WHERE id=?");name.bind(1,user);
    if(!name.step())throw Error("用户不存在。");
    Statement cards(db_,"SELECT count(*) FROM accounts WHERE owner_id=? AND type='credit' AND closed=0");cards.bind(1,user);cards.step();
    return "{\"user_id\":"+quote(std::to_string(user))+",\"username\":"+quote(name.text(0))+",\"disabled\":"+(name.value(1)?"true":"false")+
        ",\"savings\":"+quote(money(value.savings))+",\"approved\":"+quote(money(value.limit))+",\"used\":"+quote(money(value.used))+
        ",\"available\":"+quote(money(value.available()))+",\"over_limit\":"+(value.used>value.limit?"true":"false")+
        ",\"credit_accounts\":"+std::to_string(cards.value(0))+"}";
}
void Bank::funding(const std::string& key,const std::string& request,const std::string& id,const std::string& kind,Money delta) {
    Statement insert(db_,"INSERT INTO funding_events(event_key,request_id,account_number,kind,delta_cents) VALUES(?,?,?,?,?)");
    insert.bind(1,key);insert.bind(2,request);insert.bind(3,id);insert.bind(4,kind);insert.bind(5,delta);insert.step();
}
void Bank::saveReceipt(const std::string& id,const std::string& payload,const std::string& result,const std::string& time) {
    Statement insert(db_,"INSERT INTO requests(request_id,payload,result_json,created_at,actor_id) VALUES(?,?,?,?,NULLIF(?,0))");
    insert.bind(1,id);insert.bind(2,payload);insert.bind(3,result);insert.bind(4,time);insert.bind(5,actor_);insert.step();
}
std::string Bank::facilities() {
    Transaction snapshot(db_,false);refreshActor();
    Statement users(db_,"SELECT id FROM users WHERE 1=1"+(admin_?std::string(""):" AND id="+std::to_string(actor_))+" ORDER BY id");
    std::string result="{\"facilities\":[";bool first=true;
    while(users.step()){if(!first)result+=',';first=false;result+=facilityJson(users.value(0));}
    result+="],\"decisions\":[";first=true;
    Statement decisions(db_,"SELECT d.request_id,u.username,d.old_limit,d.new_limit,d.reason,d.created_at FROM limit_decisions d JOIN users u ON u.id=d.user_id WHERE (?=0 OR d.user_id=?) ORDER BY d.id DESC LIMIT 10");
    decisions.bind(1,admin_?0:actor_);decisions.bind(2,admin_?0:actor_);
    while(decisions.step()){
        if(!first)result+=',';first=false;
        result+="{\"request_id\":"+quote(decisions.text(0))+",\"username\":"+quote(decisions.text(1))+
            ",\"old_limit\":"+quote(money(decisions.value(2)))+",\"new_limit\":"+quote(money(decisions.value(3)))+
            ",\"reason\":"+quote(decisions.text(4))+",\"created_at\":"+quote(decisions.text(5))+"}";
    }
    result+="]}";snapshot.commit();return result;
}
std::string Bank::approve(const std::string& user,Money limit,const std::string& reason,const std::string& id) {
    requestId(id);
    if(limit<0||limit>MaxMoney)throw Error("授信额度超出范围。");
    if(reason.size()<2||reason.size()>600)throw Error("请填写审批依据，最多 200 个字符。");
    for(unsigned char ch:reason)if(ch<32)throw Error("审批依据不能包含控制字符。");
    Transaction transaction(db_);refreshActor();
    if(!admin_)throw Error("只有管理员可以审批授信额度。","forbidden");
    const auto uid=validOwner(user);
    const auto payload="approve|"+user+"|"+std::to_string(limit)+"|"+reason;
    const auto previous=replay(id,payload);if(!previous.empty()){transaction.commit();return previous;}
    const auto before=facility(uid);const auto time=timestamp(db_);
    const auto result="{\"request_id\":"+quote(id)+",\"kind\":\"approve\",\"user_id\":"+quote(user)+
        ",\"old_limit\":"+quote(money(before.limit))+",\"approved_limit\":"+quote(money(limit))+",\"used\":"+quote(money(before.used))+
        ",\"available\":"+quote(money(std::max<Money>(0,limit-before.used)))+",\"savings_snapshot\":"+quote(money(before.savings))+
        ",\"note\":"+quote(reason)+",\"created_at\":"+quote(time)+"}";
    saveReceipt(id,payload,result,time);
    Statement update(db_,"INSERT INTO credit_facilities(user_id,approved_limit) VALUES(?,?) ON CONFLICT(user_id) DO UPDATE SET approved_limit=excluded.approved_limit");
    update.bind(1,uid);update.bind(2,limit);update.step();
    Statement audit(db_,"INSERT INTO limit_decisions(request_id,user_id,old_limit,new_limit,savings_snapshot,debt_snapshot,actor_id,reason,created_at) VALUES(?,?,?,?,?,?,NULLIF(?,0),?,?)");
    audit.bind(1,id);audit.bind(2,uid);audit.bind(3,before.limit);audit.bind(4,limit);audit.bind(5,before.savings);audit.bind(6,before.used);
    audit.bind(7,actor_);audit.bind(8,reason);audit.bind(9,time);audit.step();
    failpoint("before_commit");transaction.commit();failpoint("after_commit");return envelope(result,false);
}
std::string Bank::reconciliation() {
    Transaction snapshot(db_,false);refreshActor();
    if(!admin_)throw Error("只有管理员可以查看资金核对报告。","forbidden");
    std::map<std::string,Money> movement;
    {Statement rows(db_,"SELECT account_number,delta_cents FROM ledger ORDER BY id");
     while(rows.step())movement[rows.text(0)]=checkedSum(movement[rows.text(0)],rows.value(1));}
    Money accounts=0,events=0,mismatches=0,pairs=0;
    {Statement rows(db_,"SELECT number,balance_cents FROM accounts");while(rows.step()){
        accounts=checkedSum(accounts,rows.value(1));if(movement[rows.text(0)]!=rows.value(1))++mismatches;}}
    {Statement rows(db_,"SELECT delta_cents FROM funding_events ORDER BY rowid");while(rows.step())events=checkedSum(events,rows.value(0));}
    {Statement rows(db_,"SELECT count(*),sum(delta_cents) FROM ledger WHERE kind IN ('transfer','repay','reclassify') GROUP BY request_id");
     while(rows.step())if(rows.value(0)!=2||rows.value(1)!=0)++pairs;}
    const bool balanced=accounts==events&&mismatches==0&&pairs==0;
    const auto result=std::string("{\"balanced\":")+(balanced?"true":"false")+",\"account_net\":"+quote(money(accounts))+
        ",\"funding_net\":"+quote(money(events))+",\"account_mismatches\":"+std::to_string(mismatches)+",\"paired_mismatches\":"+std::to_string(pairs)+
        ",\"checked_at\":"+quote(timestamp(db_))+"}";
    snapshot.commit();return result;
}

}
