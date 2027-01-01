#!/usr/bin/env python3
"""标准库 HTTP 桥接；C++ 负责账户规则，浏览器负责界面。"""
import argparse
import json
import os
from pathlib import Path
import shutil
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


def build():
    BUILD.mkdir(exist_ok=True)
    source = ROOT / 'main.cpp'
    if EXE.exists() and EXE.stat().st_mtime >= source.stat().st_mtime:
        return
    compiler = shutil.which('g++') or shutil.which('clang++')
    if not compiler:
        raise RuntimeError('未找到 C++ 编译器，请先安装支持 C++17 的 g++ 或 clang++。')
    print('正在编译 C++ 账户引擎……', flush=True)
    subprocess.run([compiler, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Wpedantic',
                    str(source), '-o', str(EXE)], check=True)


def core(data, command, *args):
    result = subprocess.run([str(EXE), '--api', str(data), command, *map(str, args)],
                            capture_output=True, text=True, encoding='utf-8', timeout=30)
    if result.returncode:
        raise ValueError(result.stderr.strip() or '账户引擎执行失败。')
    return json.loads(result.stdout)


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
            if route.path != '/api/accounts':
                self.reply(404, {'error': '页面不存在。'})
                return
            query = parse_qs(route.query)
            try:
                page = query.get('page', ['1'])[0]
                search = query.get('q', [''])[0]
                kind = query.get('type', ['all'])[0]
                if len(search) > 12 or (search and (not search.isascii() or not search.isdigit())):
                    raise ValueError('搜索内容须为最多 12 位数字。')
                self.reply(200, core(data, 'list', page, search, kind))
            except (ValueError, subprocess.TimeoutExpired) as error:
                self.reply(400, {'error': str(error)})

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
                if command not in {'create', 'deposit', 'withdraw', 'delete'}:
                    self.reply(404, {'error': '操作不存在。'})
                    return
                number = body.get('number')
                if not isinstance(number, str) or len(number) > 12:
                    raise ValueError('账号格式无效。')
                args = [number]
                if command == 'create':
                    kind = body.get('type')
                    if kind not in ('savings', 'credit'):
                        raise ValueError('账户类型无效。')
                    args.append(kind)
                elif command in ('deposit', 'withdraw'):
                    value = body.get('amount')
                    if not isinstance(value, str) or len(value) > 20:
                        raise ValueError('金额格式无效。')
                    args.append(value)
                self.reply(200, core(data, command, *args))
            except (ValueError, UnicodeError, subprocess.TimeoutExpired) as error:
                self.reply(400, {'error': str(error)})
    return Handler


def main():
    parser = argparse.ArgumentParser(description='本地银行账户管理界面')
    parser.add_argument('--port', type=int, default=8080)
    parser.add_argument('--data', type=Path, default=ROOT / 'data' / 'accounts.db')
    parser.add_argument('--open', action='store_true', help='启动后打开浏览器')
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error('端口须在 1–65535 之间。')
    try:
        build()
        data = args.data.resolve()
        data.parent.mkdir(parents=True, exist_ok=True)
        # 单进程服务器串行处理读写，防止本实例内的并发交易覆盖。
        server = HTTPServer(('127.0.0.1', args.port), make_handler(data))
        lock = lock_data(data)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f'启动失败：{error}', file=sys.stderr)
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
