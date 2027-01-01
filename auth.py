"""本地登录、密码哈希与会话；账户权限由 C++ 再次检查。"""
from contextlib import contextmanager
import base64
import hashlib
import hmac
import re
import secrets
import sqlite3
import time
import uuid

SCRYPT_N = 131072
IDLE_SECONDS = 30 * 60
SESSION_SECONDS = 8 * 60 * 60


class AuthError(Exception):
    def __init__(self, message, status=400, code='validation'):
        super().__init__(message)
        self.status, self.code = status, code


def username(value):
    if not isinstance(value, str) or not re.fullmatch(r'[A-Za-z0-9_]{3,32}', value):
        raise AuthError('用户名须为 3–32 位英文字母、数字或下划线。')
    return value.lower()


def password(value, *, creating=True):
    if not isinstance(value, str) or not (12 if creating else 1) <= len(value) <= 128:
        raise AuthError('密码须为 12–128 个字符。' if creating else '用户名或密码不正确。', 400 if creating else 401)
    try:
        value.encode('utf-8')
    except UnicodeError:
        raise AuthError('密码含有无法处理的字符。') from None
    return value


def hash_password(value):
    value = password(value)
    salt = secrets.token_bytes(16)
    digest = hashlib.scrypt(value.encode('utf-8'), salt=salt, n=SCRYPT_N, r=8, p=1, dklen=32, maxmem=256*1024*1024)
    return 'scrypt$131072$8$1$' + base64.b64encode(salt).decode() + '$' + base64.b64encode(digest).decode()


def verify_password(value, encoded):
    try:
        password(value, creating=False)
        algorithm, n, r, p, salt, expected = encoded.split('$')
        # 仅接受系统实际使用的配置，避免损坏记录引入任意内存分配。
        if (algorithm, n, r, p) != ('scrypt', '131072', '8', '1'):
            return False
        salt = base64.b64decode(salt, validate=True)
        expected = base64.b64decode(expected, validate=True)
        if len(salt) != 16 or len(expected) != 32:
            return False
        actual = hashlib.scrypt(value.encode('utf-8'), salt=salt, n=SCRYPT_N, r=8, p=1, dklen=32, maxmem=256*1024*1024)
        return hmac.compare_digest(actual, expected)
    except (ValueError, UnicodeError, AuthError):
        return False


_DUMMY = None


@contextmanager
def connect(path):
    db = sqlite3.connect(path, timeout=5, isolation_level=None)
    db.row_factory = sqlite3.Row
    try:
        db.execute('PRAGMA foreign_keys=ON')
        yield db
    finally:
        db.close()


@contextmanager
def transaction(db):
    db.execute('BEGIN IMMEDIATE')
    try:
        yield
        db.execute('COMMIT')
    except BaseException:
        db.execute('ROLLBACK')
        raise


def public_user(row):
    return {'id': str(row['id']), 'username': row['username'], 'role': row['role']}


class Auth:
    def __init__(self, path):
        global _DUMMY
        self.path = path
        if _DUMMY is None:
            _DUMMY = hash_password(secrets.token_urlsafe(24))
        with connect(path) as db:
            db.execute("INSERT OR IGNORE INTO auth_settings(key,value) VALUES('instance_id',?)", (str(uuid.uuid4()),))
            self.instance_id = db.execute("SELECT value FROM auth_settings WHERE key='instance_id'").fetchone()[0]

    def needs_setup(self):
        with connect(self.path) as db:
            return db.execute('SELECT count(*) FROM users').fetchone()[0] == 0

    def session(self, token):
        if not isinstance(token, str) or len(token) > 128 or not token:
            return None
        digest = hashlib.sha256(token.encode()).hexdigest()
        now = time.time()
        with connect(self.path) as db:
            row = db.execute('''SELECT u.id,u.username,u.role,u.disabled,u.auth_version AS current_version,
                s.auth_version,s.csrf,s.expires_at,s.last_seen FROM sessions s JOIN users u ON u.id=s.user_id
                WHERE s.token_hash=?''', (digest,)).fetchone()
            if row is None:
                return None
            if row['disabled'] or row['auth_version'] != row['current_version'] or now >= row['expires_at'] or now - row['last_seen'] >= IDLE_SECONDS:
                db.execute('DELETE FROM sessions WHERE token_hash=?', (digest,))
                return None
            db.execute('UPDATE sessions SET last_seen=? WHERE token_hash=?', (now, digest))
            return {'user': public_user(row), 'csrf': row['csrf']}

    def state(self, token):
        session = self.session(token)
        return {'needs_setup': self.needs_setup(), 'instance_id': self.instance_id,
                'user': session['user'] if session else None, 'csrf': session['csrf'] if session else None}

    def _gate(self, key, maximum, window=900):
        now = time.time()
        with connect(self.path) as db, transaction(db):
            row = db.execute('SELECT count,started FROM login_limits WHERE key=?', (key,)).fetchone()
            if row and now - row['started'] < window:
                if row['count'] >= maximum:
                    raise AuthError('尝试次数过多，请稍后再试。', 429, 'rate_limited')
                db.execute('UPDATE login_limits SET count=count+1 WHERE key=?', (key,))
            else:
                db.execute('INSERT OR REPLACE INTO login_limits(key,count,started) VALUES(?,1,?)', (key, now))
            db.execute('DELETE FROM login_limits WHERE started<?', (now-86400,))

    def create(self, name, secret, *, setup=False, actor=None, role='user', peer='local'):
        name = username(name)
        password(secret)
        if role not in ('user', 'admin'):
            raise AuthError('用户角色无效。')
        if actor is None and not setup and role != 'user':
            raise AuthError('注册只能创建普通用户。', 403, 'forbidden')
        if actor and actor['role'] != 'admin':
            raise AuthError('仅管理员可以管理用户。', 403, 'forbidden')
        if actor is None:
            self._gate('create:'+peer, 10)
        encoded = hash_password(secret)
        try:
            with connect(self.path) as db, transaction(db):
                count = db.execute('SELECT count(*) FROM users').fetchone()[0]
                if setup and count:
                    raise AuthError('管理员已经设置，请登录。', 409, 'conflict')
                if not setup and not count:
                    raise AuthError('请先创建首个管理员。', 409, 'setup_required')
                if actor:
                    self._admin(db, actor)
                chosen = 'admin' if setup else role
                result = db.execute('INSERT INTO users(username,password_hash,role) VALUES(?,?,?)', (name, encoded, chosen))
                user_id = result.lastrowid
                if setup:
                    # 升级后的全部旧账户归首个管理员；余额、流水、回执不变。
                    db.execute('UPDATE accounts SET owner_id=? WHERE owner_id IS NULL', (user_id,))
                return {'id': str(user_id), 'username': name, 'role': chosen}
        except sqlite3.IntegrityError:
            raise AuthError('用户名不可用，请换一个用户名。', 409, 'conflict') from None

    def login(self, name, secret, peer='local'):
        name = username(name)
        password(secret, creating=False)
        self._gate('login-ip:'+peer, 30)
        self._gate('login-user:'+name, 5)
        with connect(self.path) as db:
            row = db.execute('SELECT * FROM users WHERE username=?', (name,)).fetchone()
        valid = verify_password(secret, row['password_hash'] if row else _DUMMY)
        if not valid or row is None or row['disabled']:
            raise AuthError('用户名或密码不正确。', 401, 'invalid_credentials')
        token = secrets.token_urlsafe(32)
        digest = hashlib.sha256(token.encode()).hexdigest()
        csrf = secrets.token_urlsafe(32)
        now = time.time()
        with connect(self.path) as db, transaction(db):
            current = db.execute('SELECT * FROM users WHERE id=? AND disabled=0 AND auth_version=?', (row['id'], row['auth_version'])).fetchone()
            if not current:
                raise AuthError('用户名或密码不正确。', 401, 'invalid_credentials')
            db.execute('DELETE FROM sessions WHERE expires_at<=? OR last_seen<=?', (now, now-IDLE_SECONDS))
            db.execute('INSERT INTO sessions(token_hash,user_id,auth_version,csrf,created_at,expires_at,last_seen) VALUES(?,?,?,?,?,?,?)',
                       (digest, row['id'], row['auth_version'], csrf, now, now+SESSION_SECONDS, now))
            db.execute('DELETE FROM login_limits WHERE key=?', ('login-user:'+name,))
        return token, {'user': public_user(row), 'csrf': csrf, 'instance_id': self.instance_id, 'needs_setup': False}

    def logout(self, token):
        if token and len(token) <= 128:
            with connect(self.path) as db:
                db.execute('DELETE FROM sessions WHERE token_hash=?', (hashlib.sha256(token.encode()).hexdigest(),))

    def change_password(self, actor, old, new):
        password(old, creating=False)
        password(new)
        self._gate('password:'+actor['id'], 5)
        with connect(self.path) as db:
            row = db.execute('SELECT * FROM users WHERE id=? AND disabled=0', (actor['id'],)).fetchone()
        if row is None or not verify_password(old, row['password_hash']):
            raise AuthError('原密码不正确。', 400, 'invalid_credentials')
        if old == new:
            raise AuthError('新密码不能与原密码相同。')
        encoded = hash_password(new)
        with connect(self.path) as db, transaction(db):
            result = db.execute('UPDATE users SET password_hash=?,auth_version=auth_version+1 WHERE id=? AND disabled=0 AND auth_version=?',
                                (encoded, actor['id'], row['auth_version']))
            if result.rowcount != 1:
                raise AuthError('用户状态已变化，请重新登录。', 401, 'unauthenticated')
            db.execute('DELETE FROM sessions WHERE user_id=?', (actor['id'],))
            db.execute('DELETE FROM login_limits WHERE key=?', ('password:'+actor['id'],))

    @staticmethod
    def _admin(db, actor):
        if not actor or not db.execute("SELECT 1 FROM users WHERE id=? AND role='admin' AND disabled=0", (actor['id'],)).fetchone():
            raise AuthError('仅管理员可以管理用户。', 403, 'forbidden')

    def users(self, actor):
        with connect(self.path) as db:
            self._admin(db, actor)
            rows = db.execute('''SELECT u.id,u.username,u.role,u.disabled,u.created_at,
                (SELECT count(*) FROM accounts a WHERE a.owner_id=u.id AND a.closed=0) AS accounts
                FROM users u ORDER BY u.id''').fetchall()
            return {'users': [{**public_user(row), 'disabled': bool(row['disabled']),
                               'accounts': row['accounts'], 'created_at': row['created_at']} for row in rows]}

    def disable(self, actor, user_id, disabled):
        if not isinstance(user_id, str) or not user_id.isascii() or not user_id.isdigit() or len(user_id) > 18 or type(disabled) is not bool:
            raise AuthError('用户操作参数无效。')
        with connect(self.path) as db, transaction(db):
            self._admin(db, actor)
            row = db.execute('SELECT role FROM users WHERE id=?', (user_id,)).fetchone()
            if not row:
                raise AuthError('用户不存在。')
            if disabled and user_id == actor['id']:
                raise AuthError('不能停用当前登录的管理员。')
            if disabled and row['role'] == 'admin' and db.execute("SELECT count(*) FROM users WHERE role='admin' AND disabled=0").fetchone()[0] <= 1:
                raise AuthError('至少需要保留一个可用管理员。')
            db.execute('UPDATE users SET disabled=?,auth_version=auth_version+1 WHERE id=?', (int(disabled), user_id))
            db.execute('DELETE FROM sessions WHERE user_id=?', (user_id,))
