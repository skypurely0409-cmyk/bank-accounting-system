#!/usr/bin/env python3
"""标准库 HTTP 桥接；C++ 负责账户规则，浏览器负责界面。"""
import argparse
import json
import hmac
import secrets
import sqlite3
from datetime import datetime
from contextlib import closing
from http.cookies import SimpleCookie, CookieError
from auth import Auth, AuthError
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


def core(data, command, *args, actor=None):
    environment = dict(os.environ)
    environment.pop('BANK_ACTOR_ID', None)
    if actor is not None:
        environment['BANK_ACTOR_ID'] = str(actor)
    try:
        result = subprocess.run([str(EXE), '--api', str(data), command, *map(str, args)],
                                capture_output=True, text=True, encoding='utf-8', timeout=30, env=environment)
    except subprocess.TimeoutExpired:
        raise CoreError('执行超时，交易结果待确认；请使用相同请求编号重试。', 'uncertain') from None
    try:
        payload = json.loads(result.stdout)
    except (ValueError, UnicodeError):
        raise CoreError('账户引擎异常退出，交易结果待确认；请使用相同请求编号重试。', 'uncertain') from None
    if result.returncode:
        code = payload.get('code', 'internal')
        status = 401 if code == 'unauthenticated' else 403 if code == 'forbidden' else 409 if code == 'conflict' else 503 if code in {'storage','busy','internal'} else 400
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


def backup_before_auth(data):
    if not data.exists() or data.stat().st_size == 0:
        return
    with closing(sqlite3.connect(data.as_uri()+'?mode=ro', uri=True)) as original:
        version = original.execute('PRAGMA user_version').fetchone()[0]
        if version not in (1, 2):
            return
        folder = data.parent / 'backups'
        folder.mkdir(exist_ok=True)
        backup = folder / (('before-auth-' if version==1 else 'before-credit-model-')+datetime.now().strftime('%Y%m%d-%H%M%S')+'-'+secrets.token_hex(3)+'.sqlite3')
        with closing(sqlite3.connect(backup)) as destination:
            original.backup(destination)
        print('升级前数据库备份：'+str(backup), flush=True)


def make_handler(data):
    core(data, 'init')
    auth = Auth(data)
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def cookie_name(self):
            return 'bank_session_'+str(self.server.server_port)

        def token(self):
            try:
                cookies = SimpleCookie(self.headers.get('Cookie',''))
                item = cookies.get(self.cookie_name())
                return item.value if item else ''
            except CookieError:
                return ''

        def cookie(self, token=''):
            return self.cookie_name()+'='+token+'; HttpOnly; SameSite=Strict; Path=/; Max-Age='+('28800' if token else '0')

        def reply(self, status, value, mime='application/json; charset=utf-8', cookie=None, nonce=None):
            body = value if isinstance(value, bytes) else json.dumps(value, ensure_ascii=False).encode('utf-8')
            self.send_response(status)
            self.send_header('Content-Type', mime)
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Cache-Control', 'no-store')
            self.send_header('X-Content-Type-Options', 'nosniff')
            self.send_header('X-Frame-Options', 'DENY')
            self.send_header('Referrer-Policy', 'no-referrer')
            script = "'nonce-"+nonce+"'" if nonce else "'none'"
            self.send_header('Content-Security-Policy', "default-src 'self'; script-src "+script+"; style-src 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
            if cookie is not None:
                self.send_header('Set-Cookie', cookie)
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

        def principal(self, write=False):
            session = auth.session(self.token())
            if not session:
                raise AuthError('请先登录，或登录已过期。', 401, 'unauthenticated')
            expected = self.headers.get('X-User-ID')
            if expected and expected != session['user']['id']:
                raise AuthError('登录用户已变化，请刷新页面重新确认。', 401, 'unauthenticated')
            if write and not hmac.compare_digest(self.headers.get('X-CSRF-Token','').encode('utf-8'), session['csrf'].encode('ascii')):
                raise AuthError('会话校验失败，请刷新页面后重试。', 403, 'csrf')
            return session['user']

        def body(self):
            length = int(self.headers.get('Content-Length','0'))
            if not 0 < length <= 8192:
                raise ValueError('请求大小无效。')
            value = json.loads(self.rfile.read(length))
            if not isinstance(value, dict):
                raise ValueError('请求格式无效。')
            return value

        def failure(self, error):
            if isinstance(error, (AuthError, CoreError)):
                self.reply(error.status, {'error': str(error), 'code': error.code})
            elif isinstance(error, sqlite3.Error):
                self.reply(503, {'error': '数据库暂时不可用，请稍后重试。', 'code': 'storage'})
            else:
                self.reply(400, {'error': str(error), 'code': 'validation'})

        def do_GET(self):
            if not self.allowed():
                return
            route = urlsplit(self.path)
            if route.path == '/':
                nonce = secrets.token_urlsafe(24)
                html = WEB.read_text(encoding='utf-8').replace('<script>', '<script nonce="'+nonce+'">').encode('utf-8')
                self.reply(200, html, 'text/html; charset=utf-8', nonce=nonce)
                return
            query = parse_qs(route.query)
            try:
                if route.path == '/api/auth/state':
                    self.reply(200, auth.state(self.token()))
                    return
                actor = self.principal()
                page = query.get('page',['1'])[0]
                if route.path == '/api/accounts':
                    payload = core(data,'list',page,query.get('q',[''])[0],query.get('type',['all'])[0],actor=actor['id'])
                elif route.path == '/api/history':
                    payload = core(data,'history',page,query.get('number',[''])[0],actor=actor['id'])
                elif route.path == '/api/receipt':
                    payload = core(data,'receipt',query.get('request_id',[''])[0],actor=actor['id'])
                elif route.path == '/api/account':
                    payload = core(data,'show',query.get('number',[''])[0],actor=actor['id'])
                elif route.path == '/api/facilities':
                    payload = core(data,'facilities',actor=actor['id'])
                elif route.path == '/api/reconcile':
                    payload = core(data,'reconcile',actor=actor['id'])
                elif route.path == '/api/users':
                    payload = auth.users(actor)
                else:
                    self.reply(404, {'error':'页面不存在。'})
                    return
                self.reply(200,payload)
            except (AuthError,CoreError,ValueError,sqlite3.Error) as error:
                self.failure(error)

        def do_POST(self):
            if not self.allowed():
                return
            if self.headers.get('X-Bank-Client') != 'local-ui' or self.headers.get_content_type() != 'application/json':
                self.reply(403, {'error':'请使用本地管理界面提交操作。'})
                return
            path = urlsplit(self.path).path
            try:
                body = self.body()
                if path in ('/api/auth/setup','/api/auth/register','/api/auth/login'):
                    if path != '/api/auth/login':
                        auth.create(body.get('username'),body.get('password'),setup=path.endswith('/setup'),
                                    role='admin' if path.endswith('/setup') else body.get('role','user'),peer=self.client_address[0])
                    token,state = auth.login(body.get('username'),body.get('password'),peer=self.client_address[0])
                    auth.logout(self.token())
                    self.reply(200,state,cookie=self.cookie(token))
                    return
                actor = self.principal(write=True)
                if path == '/api/auth/logout':
                    auth.logout(self.token())
                    self.reply(200,{'ok':True},cookie=self.cookie())
                    return
                if path == '/api/auth/password':
                    auth.change_password(actor,body.get('old_password'),body.get('new_password'))
                    self.reply(200,{'ok':True},cookie=self.cookie())
                    return
                if path == '/api/users/create':
                    created = auth.create(body.get('username'),body.get('password'),actor=actor,role=body.get('role','user'))
                    self.reply(200,{'user':created})
                    return
                if path == '/api/users/disable':
                    auth.disable(actor,body.get('user_id'),body.get('disabled'))
                    self.reply(200,{'ok':True})
                    return
                if path == '/api/approve':
                    user,limit,reason,key=body.get('user_id'),body.get('limit'),body.get('reason'),body.get('request_id')
                    if not isinstance(user,str) or len(user)>18 or not isinstance(limit,str) or len(limit)>20 or not isinstance(reason,str) or not 2<=len(reason)<=200 or not isinstance(key,str):
                        raise ValueError('授信审批参数无效，请填写用户、额度和审批依据。')
                    self.reply(200,core(data,'approve',user,limit,reason,key,actor=actor['id']))
                    return
                if path == '/api/assign':
                    owner = body.get('owner_id')
                    number = body.get('number')
                    if not isinstance(owner,str) or len(owner)>18 or not isinstance(number,str):
                        raise ValueError('账户归属参数无效。')
                    self.reply(200,core(data,'assign',number,owner,actor=actor['id']))
                    return
                command = path.removeprefix('/api/')
                if command not in {'create','deposit','withdraw','transfer','delete','consume','repay','reclassify'}:
                    self.reply(404,{'error':'操作不存在。'})
                    return
                number,request_id = body.get('number'),body.get('request_id')
                if not isinstance(number,str) or len(number)>12:
                    raise ValueError('账号格式无效。')
                if not isinstance(request_id,str) or not 8<=len(request_id)<=80:
                    raise ValueError('缺少有效的请求编号，请刷新页面。')
                args=[number]
                if command=='create':
                    kind=body.get('type')
                    if kind not in ('savings','credit'):
                        raise ValueError('账户类型无效。')
                    args.append(kind)
                    if 'owner_id' in body:
                        owner=body['owner_id']
                        if not isinstance(owner,str) or len(owner)>18:
                            raise ValueError('归属用户无效。')
                        args.append(owner)
                elif command in ('deposit','withdraw','transfer','consume','repay','reclassify'):
                    value=body.get('amount')
                    if not isinstance(value,str) or len(value)>20:
                        raise ValueError('金额格式无效。')
                    if command in ('transfer','repay','reclassify'):
                        target=body.get('target')
                        if not isinstance(target,str) or len(target)>12:
                            raise ValueError('收款账号格式无效。')
                        args.append(target)
                    args.append(value)
                    if command=='consume':
                        note=body.get('note')
                        if not isinstance(note,str) or not 2<=len(note)<=80:
                            raise ValueError('请填写 2–80 个字符的商户或消费说明。')
                        args.append(note)
                self.reply(200,core(data,command,*args,request_id,actor=actor['id']))
            except (AuthError,CoreError,ValueError,UnicodeError,sqlite3.Error) as error:
                self.failure(error)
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
        data = args.data.resolve()
        data.parent.mkdir(parents=True, exist_ok=True)
        lock = lock_data(data)
        build()
        backup_before_auth(data)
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
    except (OSError, RuntimeError, CoreError, sqlite3.Error, subprocess.CalledProcessError) as error:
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
