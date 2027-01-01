#include "src/bank.hpp"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>

namespace {
std::string ask(const std::string& prompt) {
    std::cout << prompt;std::string value;
    if(!std::getline(std::cin,value))throw bank::Error("输入结束。");
    return value;
}
std::string newId() {
    std::random_device random;
    return "console-"+std::to_string(std::chrono::system_clock::now().time_since_epoch().count())+"-"+std::to_string(random());
}
}
int main(int argc,char* argv[]) {
    if(argc>=2&&std::string(argv[1])=="--api"){
        try {
            if(argc<4)throw bank::Error("命令参数不完整。");
            const auto* actor=std::getenv("BANK_ACTOR_ID");
            bank::Bank service(argv[2],actor?actor:"");const std::string command=argv[3];
            std::string result;
            if(command=="init"&&argc==4)result=service.initialize();
            else if(command=="list"&&argc==7)result=service.list(bank::integer(argv[4]),argv[5],argv[6]);
            else if(command=="history"&&argc==6)result=service.history(bank::integer(argv[4]),argv[5]);
            else if(command=="receipt"&&argc==5)result=service.receipt(argv[4]);
            else if(command=="assign"&&argc==6)result=service.assign(argv[4],argv[5]);
            else if(command=="show"&&argc==5)result=service.show(argv[4]);
            else if(command=="import"&&argc==6)result=service.importLegacy(argv[4],argv[5]);
            else {
                bank::Request request;request.command=command;
                if(command=="create"&&(argc==7||argc==8)){request.number=argv[4];request.type=argv[5];request.id=argv[argc-1];if(argc==8)request.owner=argv[6];}
                else if((command=="deposit"||command=="withdraw")&&argc==7){request.number=argv[4];request.cents=bank::amount(argv[5]);request.id=argv[6];}
                else if(command=="transfer"&&argc==8){request.number=argv[4];request.target=argv[5];request.cents=bank::amount(argv[6]);request.id=argv[7];}
                else if(command=="delete"&&argc==6){request.number=argv[4];request.id=argv[5];}
                else throw bank::Error("操作或参数无效。");
                result=service.execute(request);
            }
            std::cout<<result<<'\n';return 0;
        }catch(const bank::Error& error){
            std::cout<<"{\"error\":"<<bank::quote(error.what())<<",\"code\":"<<bank::quote(error.code)<<"}\n";
            return error.code=="storage"||error.code=="busy"?2:1;
        }catch(const std::exception& error){
            std::cerr<<error.what()<<'\n';std::cout<<"{\"error\":\"程序异常，请使用相同请求编号确认结果。\",\"code\":\"internal\"}\n";return 2;
        }
    }
    const std::string path=argc==2?argv[1]:"bank.sqlite3";
    std::cout<<"\n========== 银行账户管理系统 · SQLite ==========\n";
    while(std::cin){
        try{
            const auto choice=ask("\n1 开户  2 查询  3 存款  4 取款  5 注销  6 转账  7 流水  0 退出\n请选择：");
            if(choice=="0")break;
            if(choice.size()!=1||choice<"1"||choice>"7")throw bank::Error("菜单编号无效。");
            bank::Bank service(path);
            if(choice=="7"){std::cout<<service.history(1,ask("账号（留空查看全部）："))<<'\n';continue;}
            bank::Request request;request.id=newId();
            if(choice=="1"){
                const auto type=ask("账户类型（1 储蓄 / 2 信用）：");
                if(type!="1"&&type!="2")throw bank::Error("账户类型无效。");
                request.command="create";request.type=type=="1"?"savings":"credit";
                request.number=bank::number(ask("账号（6–12 位）："));
            }else{
                request.number=bank::number(ask("账号："));
                if(choice=="2"){std::cout<<service.show(request.number)<<'\n';continue;}
                if(choice=="5")request.command="delete";
                else{
                    request.command=choice=="3"?"deposit":choice=="4"?"withdraw":"transfer";
                    if(choice=="6")request.target=bank::number(ask("转入账号："));
                    request.cents=bank::amount(ask("金额（元）："));
                }
            }
            std::cout<<"请求编号："<<request.id<<'\n'<<service.execute(request)<<'\n';
        }catch(const std::exception& error){if(std::cin)std::cout<<"提示："<<error.what()<<'\n';}
    }
    std::cout<<"感谢使用，再见！\n";
}
