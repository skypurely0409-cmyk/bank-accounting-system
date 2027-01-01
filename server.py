#!/usr/bin/env python3
"""标准库 HTTP 桥接；C++ 负责账户规则，浏览器负责界面。"""
import argparse
import json
import os
from pathlib import Path
import shutil
import shlex
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, urlsplit
import webbrowser

ROOT = Path(__file__).resolve().parent
WEB = ROOT / 'web' / 'index.html'
BUILD = ROOT / '.build'
EXE = BUILD / ('bank.exe' if os.name == 'nt' else 'bank')


class CoreError(Exception):
    def __init__(self, message, code='internal', status=503):
        super().__init__(message)
        self.code = code
        self.status = status


def build(testing=False):
    BUILD.mkdir(exist_ok=True)
    target = BUILD / (('bank-tests.exe' if os.name == 'nt' else 'bank-tests') if testing else EXE.name)
    # 使用明确的编译清单，避免 U 盘上的 AppleDouble（._*.cpp）和其他
    # 隐藏文件被 glob 当作源码。头文件检查也使用同一清单。
    modules = ('account', 'database', 'bank')
    sources = [ROOT / 'main.cpp', *(ROOT / 'src' / (name + '.cpp') for name in modules)]
    headers = [ROOT / 'src' / (name + '.hpp') for name in modules]
    compiler = shutil.which(os.environ.get('CXX', 'g++')) or shutil.which('clang++')
    if not compiler:
        raise RuntimeError('未找到 C++17 编译器，请先安装 g++ 或 clang++。')
    command = [compiler, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Wpedantic',
               *(['-DBANK_TESTING'] if testing else []), *shlex.split(os.environ.get('SQLITE3_CFLAGS', '')), *map(str, sources),
               *shlex.split(os.environ.get('SQLITE3_LDFLAGS', '-lsqlite3')), '-o', str(target)]
    manifest = BUILD / ('build-tests.json' if testing else 'build.json')
    if (target.exists() and manifest.exists() and
            json.loads(manifest.read_text()) == command and
            target.stat().st_mtime >= max(path.stat().st_mtime for path in sources + headers)):
        return target
    print('正在编译 C++ / SQLite 账户引擎……', flush=True)
    subprocess.run(command, check=True)
    manifest.write_text(json.dumps(command))
    return target


def core(data, command, *args):
    try:
        result = subprocess.run([str(EXE), '--api', str(data), command, *map(str, args)],
                                capture_output=True, text=True, encoding='utf-8', timeout=30)
    except subprocess.TimeoutExpired:
        raise CoreError('执行超时，交易结果待确认；请使用相同请求编号重试。', 'uncertain') from None
    try:
        payload = json.loads(result.stdout)
    except (ValueError, UnicodeError):
        raise CoreError('账户引擎异常退出，交易结果待确认；请使用相同请求编号重试。', 'uncertain') from None
    if result.returncode:
        code = payload.get('code', 'internal')
        status = 409 if code == 'conflict' else 503 if code in {'storage','busy','internal'} else 400
        raise CoreError(payload.get('error', '操作失败。'), code, status)
    return payload


def lock_data(data):
    """持有系统文件锁；退出或异常结束后由系统释放。"""
    lock = open(str(data) + '.lock', 'a+b')
    try:
        if os.name == 'nt':
            import msvcrt
            if lock.seek(0, 2) == 0:
                lock.write(b'0')
                lock.flush()
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        lock.close()
        raise RuntimeError('该数据文件已由另一服务使用，请先关闭原服务。') from None
    return lock


def make_handler(data):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def reply(self, status, value, mime='application/json; charset=utf-8'):
            body = value if isinstance(value, bytes) else json.dumps(value, ensure_ascii=False).encode('utf-8')
            self.send_response(status)
            self.send_header('Content-Type', mime)
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Cache-Control', 'no-store')
            self.send_header('X-Content-Type-Options', 'nosniff')
            self.send_header('X-Frame-Options', 'DENY')
            self.send_header('Referrer-Policy', 'no-referrer')
            self.send_header('Content-Security-Policy', "default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
            self.end_headers()
            self.wfile.write(body)

        def allowed(self):
            hosts = {f'127.0.0.1:{self.server.server_port}', f'localhost:{self.server.server_port}'}
            if self.headers.get('Host') not in hosts:
                self.reply(403, {'error': '请通过本机地址访问。'})
                return False
            origin = self.headers.get('Origin')
            if origin and origin not in {f'http://{host}' for host in hosts}:
                self.reply(403, {'error': '请求来源无效。'})
                return False
            return True

        def do_GET(self):
            if not self.allowed():
                return
            route = urlsplit(self.path)
            if route.path == '/':
                self.reply(200, WEB.read_bytes(), 'text/html; charset=utf-8')
                return
            query = parse_qs(route.query)
            try:
                page = query.get('page', ['1'])[0]
                if route.path == '/api/accounts':
                    search = query.get('q', [''])[0]
                    kind = query.get('type', ['all'])[0]
                    if len(search) > 12 or (search and (not search.isascii() or not search.isdigit())):
                        raise ValueError('搜索内容须为最多 12 位数字。')
                    payload = core(data, 'list', page, search, kind)
                elif route.path == '/api/history':
                    payload = core(data, 'history', page, query.get('number', [''])[0])
                elif route.path == '/api/receipt':
                    payload = core(data, 'receipt', query.get('request_id', [''])[0])
                else:
                    self.reply(404, {'error': '页面不存在。'})
                    return
                self.reply(200, payload)
            except CoreError as error:
                self.reply(error.status, {'error': str(error), 'code': error.code})
            except ValueError as error:
                self.reply(400, {'error': str(error), 'code': 'validation'})

        def do_POST(self):
            if not self.allowed():
                return
            if self.headers.get('X-Bank-Client') != 'local-ui' or self.headers.get_content_type() != 'application/json':
                self.reply(403, {'error': '请使用本地管理界面提交操作。'})
                return
            try:
                length = int(self.headers.get('Content-Length', '0'))
                if not 0 < length <= 2048:
                    raise ValueError('请求大小无效。')
                body = json.loads(self.rfile.read(length))
                if not isinstance(body, dict):
                    raise ValueError('请求格式无效。')
                command = urlsplit(self.path).path.removeprefix('/api/')
                if command not in {'create', 'deposit', 'withdraw', 'transfer', 'delete'}:
                    self.reply(404, {'error': '操作不存在。'})
                    return
                number = body.get('number')
                if not isinstance(number, str) or len(number) > 12:
                    raise ValueError('账号格式无效。')
                request_id = body.get('request_id')
                if not isinstance(request_id, str) or not 8 <= len(request_id) <= 80:
                    raise ValueError('缺少有效的请求编号，请刷新页面。')
                args = [number]
                if command == 'create':
                    kind = body.get('type')
                    if kind not in ('savings', 'credit'):
                        raise ValueError('账户类型无效。')
                    args.append(kind)
                elif command in ('deposit', 'withdraw', 'transfer'):
                    value = body.get('amount')
                    if not isinstance(value, str) or len(value) > 20:
                        raise ValueError('金额格式无效。')
                    if command == 'transfer':
                        target = body.get('target')
                        if not isinstance(target, str) or len(target) > 12:
                            raise ValueError('收款账号格式无效。')
                        args.append(target)
                    args.append(value)
                args.append(request_id)
                self.reply(200, core(data, command, *args))
            except CoreError as error:
                self.reply(error.status, {'error': str(error), 'code': error.code})
            except (ValueError, UnicodeError) as error:
                self.reply(400, {'error': str(error), 'code': 'validation'})
    return Handler


def main():
    parser = argparse.ArgumentParser(description='本地银行账户管理界面')
    parser.add_argument('--port', type=int, default=8080)
    parser.add_argument('--data', type=Path, default=ROOT / 'data' / 'bank.sqlite3')
    parser.add_argument('--legacy-data', type=Path, help='向空数据库导入 BANK_V2 文本文件')
    parser.add_argument('--open', action='store_true', help='启动后打开浏览器')
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error('端口须在 1–65535 之间。')
    lock = None
    server = None
    try:
        build()
        data = args.data.resolve()
        data.parent.mkdir(parents=True, exist_ok=True)
        lock = lock_data(data)
        initial = core(data, 'init')
        legacy = args.legacy_data
        if legacy is None and data == (ROOT / 'data' / 'bank.sqlite3').resolve():
            candidate = ROOT / 'data' / 'accounts.db'
            if candidate.exists():
                legacy = candidate
        if legacy and not initial['has_activity']:
            migrated = core(data, 'import', legacy.resolve(), 'migration-v2-default')
            print(f"已导入 {migrated['transaction']['imported']} 个旧版账户；原文件保留。", flush=True)
        elif args.legacy_data:
            raise RuntimeError('目标数据库已有数据，不能重复导入。')
        # 第一阶段仍串行处理 HTTP；数据库事务可保护独立进程的写入。
        server = HTTPServer(('127.0.0.1', args.port), make_handler(data))
    except (OSError, RuntimeError, CoreError, subprocess.CalledProcessError) as error:
        print(f'启动失败：{error}', file=sys.stderr)
        if server:
            server.server_close()
        if lock:
            lock.close()
        return 1
    address = f'http://127.0.0.1:{args.port}'
    print(f'\n银行账户管理系统已启动：{address}\n数据文件：{data}\n按 Ctrl+C 关闭服务。', flush=True)
    if args.open:
        threading.Timer(0.5, lambda: webbrowser.open(address)).start()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print('\n服务已关闭，账户数据已保留。')
    finally:
        server.server_close()
        lock.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
