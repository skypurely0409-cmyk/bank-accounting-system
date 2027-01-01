"""SQLite、转账、幂等、故障恢复测试。测试使用临时数据库；故障钩子仅在测试构建中启用。"""
from contextlib import contextmanager
import concurrent.futures
from http.client import HTTPConnection
import importlib.util
import json
import os
import shutil
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import threading
import unittest
import uuid
from unittest.mock import patch
from http.server import HTTPServer

ROOT = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('bank_server', ROOT / 'server.py')
server = importlib.util.module_from_spec(spec)
spec.loader.exec_module(server)
server.EXE = Path(os.environ['BANK_TEST_EXE']).resolve() if os.environ.get('BANK_TEST_EXE') else server.build(testing=True)


@contextmanager
def connection(path):
    db = sqlite3.connect(path)
    try:
        with db:
            yield db
    finally:
        db.close()


class BankTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.data = Path(self.temp.name) / 'bank.sqlite3'

    def tearDown(self):
        self.temp.cleanup()

    def run_core(self, command, *args, request_id=None, valid=True, env=None, crash=False, actor=None):
        if command in {'create', 'deposit', 'withdraw', 'transfer', 'delete', 'import'}:
            args = (*args, request_id or str(uuid.uuid4()))
        options = dict(os.environ)
        options.pop('BANK_FAILPOINT', None)
        options.pop('BANK_CRASHPOINT', None)
        options.pop('BANK_ACTOR_ID', None)
        if actor is not None:
            options['BANK_ACTOR_ID'] = str(actor)
        options.update(env or {})
        result = subprocess.run([str(server.EXE), '--api', str(self.data), command, *map(str, args)],
                                text=True, capture_output=True, encoding='utf-8', timeout=30, env=options)
        self.assertNotIn('Sanitizer', result.stderr)
        if crash:
            self.assertEqual(result.returncode, 86, result.stdout + result.stderr)
            return
        self.assertEqual(result.returncode == 0, valid, result.stdout + result.stderr)
        return json.loads(result.stdout)

    def state(self, page=1, query='', kind='all'):
        return self.run_core('list', page, query, kind)

    def balance(self, number='123456'):
        return self.run_core('show', number)['balance']

    def setup_pair(self, amount='100'):
        self.run_core('create', '123456', 'savings')
        self.run_core('create', '654321', 'credit')
        self.run_core('deposit', '123456', amount)

    def invariant(self):
        with connection(self.data) as db:
            self.assertEqual(db.execute('PRAGMA integrity_check').fetchone()[0], 'ok')
            self.assertEqual(db.execute('PRAGMA foreign_key_check').fetchall(), [])
            rows = db.execute('SELECT a.number,a.balance_cents,coalesce(sum(l.delta_cents),0) FROM accounts a LEFT JOIN ledger l ON l.account_number=a.number GROUP BY a.number').fetchall()
            for number, balance, deltas in rows:
                self.assertEqual(balance, deltas, number)
            transfers = db.execute("SELECT request_id,count(*),sum(delta_cents) FROM ledger WHERE kind='transfer' GROUP BY request_id").fetchall()
            for request, count, net in transfers:
                self.assertEqual((count, net), (2, 0), request)
            orphan = db.execute('SELECT count(*) FROM requests r WHERE NOT EXISTS(SELECT 1 FROM ledger l WHERE l.request_id=r.request_id)').fetchone()[0]
            self.assertEqual(orphan, 0)

    def test_validation_and_duplicates(self):
        for number in ['12', '-123456', '012345', '1234567890123', 'abcdef', '１２３４５６']:
            self.run_core('create', number, 'savings', valid=False)
        self.run_core('create', '123456', 'savings')
        self.run_core('create', '123456', 'credit', valid=False)
        self.run_core('create', '123457', 'invalid', valid=False)
        for value in ['0', '-100', '0.001', '1e2', '1.2.3', 'NaN', 'Infinity', '90000000000.01', '999999999999999999999999999999']:
            self.run_core('deposit', '123456', value, valid=False)
            self.run_core('withdraw', '123456', value, valid=False)
        self.assertEqual(self.balance(), '0.00')
        self.invariant()

    def test_savings_and_precise_cents(self):
        self.run_core('create', '123456', 'savings')
        self.run_core('deposit', '123456', '0.10')
        self.run_core('deposit', '123456', '0.20')
        self.assertEqual(self.balance(), '0.30')
        self.run_core('withdraw', '123456', '0.31', valid=False)
        self.run_core('delete', '123456', valid=False)
        self.run_core('withdraw', '123456', '0.30')
        self.run_core('delete', '123456')
        self.assertEqual(self.state()['total'], 0)
        self.assertEqual(self.run_core('history', 1, '123456')['total'], 5)
        self.run_core('create', '123456', 'savings', valid=False)
        self.invariant()

    def test_credit_tier_boundaries_and_debt(self):
        for index, (funds, allowance) in enumerate([
            ('10000', '500.00'), ('10000.01', '750.00'), ('100000', '7500.00'),
            ('100000.01', '10000.00'), ('200000', '20000.00'), ('200000.01', '30000.00')]):
            number = str(100000 + index)
            self.run_core('create', number, 'credit')
            self.run_core('deposit', number, funds)
            account = self.run_core('show', number)
            self.assertEqual(account['allowance'], allowance)
            self.run_core('withdraw', number, account['available'])
            self.run_core('withdraw', number, '0.01', valid=False)
            self.run_core('delete', number, valid=False)
        self.invariant()

    def test_transfer_conserves_money_and_records_both_sides(self):
        self.setup_pair()
        result = self.run_core('transfer', '123456', '654321', '12.34')
        self.assertEqual((self.balance(), self.balance('654321')), ('87.66', '12.34'))
        self.assertEqual(self.state()['net'], '100.00')
        history = self.run_core('history', 1, '')['entries']
        pair = [item for item in history if item['request_id'] == result['transaction']['request_id']]
        self.assertEqual({item['delta'] for item in pair}, {'-12.34', '12.34'})
        self.assertEqual(len(pair), 2)
        self.invariant()

    def test_transfer_cannot_use_overdraft_or_same_account(self):
        self.setup_pair()
        self.run_core('deposit', '654321', '100')
        self.run_core('transfer', '654321', '123456', '101', valid=False)
        self.run_core('transfer', '123456', '123456', '1', valid=False)
        self.run_core('transfer', '123456', '999999', '1', valid=False)
        self.assertEqual((self.balance(), self.balance('654321')), ('100.00', '100.00'))
        self.invariant()

    def test_recipient_overflow_rolls_back_debit(self):
        self.setup_pair()
        self.run_core('deposit', '654321', '90000000000')
        self.run_core('transfer', '123456', '654321', '0.01', valid=False)
        self.assertEqual(self.balance(), '100.00')
        self.assertEqual(self.balance('654321'), '90000000000.00')
        self.invariant()

    def test_idempotency_replays_original_receipt(self):
        self.setup_pair()
        key = 'transfer-replay-test'
        first = self.run_core('transfer', '123456', '654321', '10.00', request_id=key)
        self.run_core('deposit', '123456', '1')
        replay = self.run_core('transfer', '123456', '654321', '10', request_id=key)
        self.assertTrue(replay['replayed'])
        self.assertEqual(first['transaction'], replay['transaction'])
        self.assertEqual(self.balance(), '91.00')
        self.assertEqual(self.run_core('receipt', key)['transaction'], first['transaction'])
        self.invariant()

    def test_request_key_conflict_is_rejected(self):
        self.setup_pair()
        key = 'same-request-key'
        self.run_core('deposit', '123456', '10', request_id=key)
        result = self.run_core('deposit', '123456', '11', request_id=key, valid=False)
        self.assertEqual(result['code'], 'conflict')
        result = self.run_core('withdraw', '123456', '10', request_id=key, valid=False)
        self.assertEqual(result['code'], 'conflict')
        self.assertEqual(self.balance(), '110.00')
        self.invariant()

    def test_failed_request_can_be_retried_after_correction(self):
        self.setup_pair()
        key = 'failed-request-retry'
        self.run_core('transfer', '123456', '654321', '101', request_id=key, valid=False)
        self.assertFalse(self.run_core('receipt', key)['found'])
        self.run_core('deposit', '123456', '1')
        self.run_core('transfer', '123456', '654321', '101', request_id=key)
        self.assertEqual(self.balance(), '0.00')
        self.invariant()

    def test_processes_with_same_request_execute_once(self):
        self.setup_pair()
        def task(_):
            return self.run_core('transfer', '123456', '654321', '1', request_id='parallel-same-request')
        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
            results = list(pool.map(task, range(12)))
        self.assertEqual(sum(not item['replayed'] for item in results), 1)
        self.assertEqual((self.balance(), self.balance('654321')), ('99.00', '1.00'))
        self.invariant()

    def test_competing_withdrawals_never_overdraw_savings(self):
        self.setup_pair()
        def task(_):
            result = subprocess.run([str(server.EXE), '--api', str(self.data), 'withdraw', '123456', '20', str(uuid.uuid4())], capture_output=True, text=True, timeout=30)
            self.assertIn(result.returncode, [0, 1], result.stdout + result.stderr)
            return result.returncode
        with concurrent.futures.ThreadPoolExecutor(max_workers=5) as pool:
            results = list(pool.map(task, range(10)))
        self.assertEqual(results.count(0), 5)
        self.assertEqual(self.balance(), '0.00')
        self.invariant()

    def test_fault_exception_rolls_back_accounts_and_ledger(self):
        self.setup_pair()
        for point in ['after_debit', 'before_commit']:
            self.run_core('transfer', '123456', '654321', '10', request_id='fault-'+point,
                          env={'BANK_FAILPOINT': point}, valid=False)
            self.assertEqual((self.balance(), self.balance('654321')), ('100.00', '0.00'))
            self.assertFalse(self.run_core('receipt', 'fault-'+point)['found'])
            self.invariant()

    def test_process_crash_before_commit_recovers(self):
        self.setup_pair()
        for point in ['after_debit', 'before_commit']:
            key = 'crash-'+point
            self.run_core('transfer', '123456', '654321', '10', request_id=key, env={'BANK_CRASHPOINT': point}, crash=True)
            self.assertEqual((self.balance(), self.balance('654321')), ('100.00', '0.00'))
            self.assertFalse(self.run_core('receipt', key)['found'])
            self.invariant()

    def test_commit_then_lost_response_replays_without_second_debit(self):
        self.setup_pair()
        key = 'crash-after-commit'
        self.run_core('transfer', '123456', '654321', '10', request_id=key, env={'BANK_CRASHPOINT': 'after_commit'}, crash=True)
        replay = self.run_core('transfer', '123456', '654321', '10', request_id=key)
        self.assertTrue(replay['replayed'])
        self.assertEqual((self.balance(), self.balance('654321')), ('90.00', '10.00'))
        self.invariant()

    def test_storage_error_during_ledger_insert_rolls_back(self):
        self.setup_pair()
        with connection(self.data) as db:
            db.execute("CREATE TRIGGER test_failure BEFORE INSERT ON ledger WHEN NEW.kind='transfer' BEGIN SELECT RAISE(ABORT,'injected write failure'); END")
        self.run_core('transfer', '123456', '654321', '10', request_id='storage-failure-test', valid=False)
        self.assertEqual((self.balance(), self.balance('654321')), ('100.00', '0.00'))
        self.assertFalse(self.run_core('receipt', 'storage-failure-test')['found'])
        self.invariant()

    def test_ledger_and_receipts_are_append_only(self):
        self.setup_pair()
        with connection(self.data) as db:
            for query in ['DELETE FROM ledger', 'UPDATE ledger SET delta_cents=0', 'DELETE FROM requests', "UPDATE requests SET payload='x'"]:
                with self.assertRaises(sqlite3.IntegrityError):
                    db.execute(query)
        self.invariant()

    def test_legacy_import_preserves_file_and_opening_balances(self):
        source = Path(self.temp.name) / 'accounts.db'
        contents = b'BANK_V2\r\n123456 savings 125\r\n654321 credit -5000\r\n'
        source.write_bytes(contents)
        first = self.run_core('import', source, request_id='legacy-import-test')
        self.assertEqual(first['transaction']['imported'], 2)
        self.assertEqual((self.balance(), self.balance('654321')), ('1.25', '-50.00'))
        self.assertTrue(self.run_core('import', source, request_id='legacy-import-test')['replayed'])
        self.assertEqual(source.read_bytes(), contents)
        self.run_core('import', source, valid=False)
        self.invariant()

    def test_bad_legacy_import_is_atomic(self):
        source = Path(self.temp.name) / 'accounts.db'
        source.write_text('BANK_V2\n123456 savings 100\n123456 credit 0\n')
        self.run_core('import', source, valid=False)
        self.assertEqual(self.state()['total'], 0)
        self.assertFalse(self.run_core('init')['has_activity'])
        self.invariant()

    def test_ten_thousand_accounts_search_pagination_and_exact_totals(self):
        source = Path(self.temp.name) / 'large.db'
        cents = 8999999999999
        source.write_text('BANK_V2\n'+''.join(f'{100000+i} savings {cents}\n' for i in range(10050)))
        self.run_core('import', source)
        self.run_core('create', '999999999999', 'credit')
        state = self.state(page=1006)
        self.assertEqual((state['total'], state['pages'], len(state['accounts'])), (10051, 1006, 1))
        total = cents * 10050
        self.assertEqual(state['net'], f'{total//100}.{total%100:02d}')
        self.assertEqual(self.state(kind='credit')['matched'], 1)
        self.assertEqual(self.state(query='999999')['matched'], 1)
        self.invariant()

    def test_corrupt_or_unrelated_database_not_overwritten(self):
        self.data.write_bytes(b'BANK_V2\n123456 savings 100\n')
        before = self.data.read_bytes()
        self.run_core('init', valid=False)
        self.assertEqual(self.data.read_bytes(), before)
        self.data.unlink()
        with connection(self.data) as db:
            db.execute('CREATE TABLE unrelated(value TEXT)')
            db.execute("INSERT INTO unrelated VALUES('keep')")
        self.run_core('init', valid=False)
        with connection(self.data) as db:
            self.assertEqual(db.execute('SELECT value FROM unrelated').fetchone()[0], 'keep')

    def test_console_persistence_and_eof(self):
        result = subprocess.run([str(server.EXE), str(self.data)], input='1\n1\n123456\n3\n123456\n1.25\n0\n', capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(self.balance(), '1.25')
        result = subprocess.run([str(server.EXE), str(self.data)], input='x\n1\n', capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0)
        self.assertIn('再见', result.stdout)
        self.invariant()

    def test_service_lock_released_on_close(self):
        first = server.lock_data(self.data)
        try:
            with self.assertRaises(RuntimeError): server.lock_data(self.data)
        finally: first.close()
        second = server.lock_data(self.data)
        second.close()

    def test_build_ignores_usb_appledouble_files(self):
        root = Path(self.temp.name) / 'usb-project'
        (root / 'src').mkdir(parents=True)
        shutil.copy2(ROOT / 'main.cpp', root / 'main.cpp')
        for name in ('account', 'database', 'bank'):
            for suffix in ('.cpp', '.hpp'):
                shutil.copy2(ROOT / 'src' / (name + suffix), root / 'src' / (name + suffix))
                (root / 'src' / ('._' + name + suffix)).write_bytes(b'\x00\x05\x16\x07AppleDouble metadata, not C++')
        (root / 'src' / '.hidden.cpp').write_text('this is not source code')
        build = root / '.build'
        exe = build / server.EXE.name
        with patch.object(server, 'ROOT', root), patch.object(server, 'BUILD', build), patch.object(server, 'EXE', exe):
            built = server.build()
            command = json.loads((build / 'build.json').read_text())
            self.assertFalse(any(Path(arg).name.startswith('.') and arg.endswith(('.cpp', '.hpp')) for arg in command))
            result = subprocess.run([str(built), '--api', str(root / 'test.sqlite3'), 'init'], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertTrue(json.loads(result.stdout)['ok'])

    def test_v1_upgrade_backup_and_first_admin_preserve_financial_data(self):
        schema = "\nCREATE TABLE accounts(\n number TEXT PRIMARY KEY CHECK(length(number) BETWEEN 6 AND 12 AND number NOT GLOB '*[^0-9]*' AND substr(number,1,1) BETWEEN '1' AND '9'),\n type TEXT NOT NULL CHECK(type IN ('savings','credit')),\n balance_cents INTEGER NOT NULL CHECK(typeof(balance_cents)='integer' AND balance_cents BETWEEN -9000000000000 AND 9000000000000),\n closed INTEGER NOT NULL DEFAULT 0 CHECK(closed IN (0,1)),\n created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now')),\n CHECK(type='credit' OR balance_cents>=0), CHECK(closed=0 OR balance_cents=0)\n);\nCREATE TABLE requests(\n request_id TEXT PRIMARY KEY,\n payload TEXT NOT NULL,\n result_json TEXT NOT NULL,\n created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now'))\n);\nCREATE TABLE ledger(\n id INTEGER PRIMARY KEY,\n request_id TEXT NOT NULL REFERENCES requests(request_id),\n account_number TEXT NOT NULL REFERENCES accounts(number),\n kind TEXT NOT NULL CHECK(kind IN ('create','deposit','withdraw','transfer','delete','import')),\n counterparty TEXT REFERENCES accounts(number),\n delta_cents INTEGER NOT NULL CHECK(typeof(delta_cents)='integer'),\n balance_after INTEGER NOT NULL CHECK(typeof(balance_after)='integer' AND balance_after BETWEEN -9000000000000 AND 9000000000000),\n created_at TEXT NOT NULL DEFAULT(strftime('%Y-%m-%dT%H:%M:%fZ','now')),\n UNIQUE(request_id,account_number)\n);\nCREATE INDEX ledger_account_id ON ledger(account_number,id DESC);\nCREATE TRIGGER ledger_no_update BEFORE UPDATE ON ledger BEGIN SELECT RAISE(ABORT,'ledger is append-only'); END;\nCREATE TRIGGER ledger_no_delete BEFORE DELETE ON ledger BEGIN SELECT RAISE(ABORT,'ledger is append-only'); END;\nCREATE TRIGGER request_no_update BEFORE UPDATE ON requests BEGIN SELECT RAISE(ABORT,'receipts are immutable'); END;\nCREATE TRIGGER request_no_delete BEFORE DELETE ON requests BEGIN SELECT RAISE(ABORT,'receipts are immutable'); END;\nPRAGMA application_id=1111576139;\nPRAGMA user_version=1;\n"
        original={'request_id':'legacy-deposit-key','kind':'deposit','number':'123456','target':'','amount':'100.00','balance':'100.00','target_balance':None,'created_at':'2026-12-31T00:00:00Z'}
        with connection(self.data) as db:
            db.executescript(schema)
            db.execute("INSERT INTO accounts(number,type,balance_cents) VALUES('123456','savings',10000)")
            db.execute('INSERT INTO requests(request_id,payload,result_json) VALUES(?,?,?)',('legacy-deposit-key','deposit|123456|||10000',json.dumps(original)))
            db.execute("INSERT INTO ledger(request_id,account_number,kind,delta_cents,balance_after) VALUES('legacy-deposit-key','123456','deposit',10000,10000)")
        server.backup_before_auth(self.data)
        backups=list((self.data.parent/'backups').glob('*.sqlite3'))
        self.assertEqual(len(backups),1)
        with connection(backups[0]) as db:self.assertEqual(db.execute('PRAGMA user_version').fetchone()[0],1)
        self.run_core('init')
        with connection(self.data) as db:self.assertEqual(db.execute('PRAGMA user_version').fetchone()[0],2)
        auth=server.Auth(self.data)
        admin=auth.create('owneradmin','Temporary-Upgrade-Password-2027',setup=True)
        self.assertEqual(self.run_core('list',1,'','all',actor=admin['id'])['accounts'][0]['owner_id'],admin['id'])
        self.assertEqual(self.balance(),'100.00')
        self.assertEqual(self.run_core('receipt','legacy-deposit-key',actor=admin['id'])['transaction'],original)
        self.invariant()

    def test_http_end_to_end_and_request_conflict(self):
        http = HTTPServer(('127.0.0.1', 0), server.make_handler(self.data))
        thread = threading.Thread(target=http.serve_forever, daemon=True); thread.start()
        cookie = ''
        def request(method, path, body=None, headers=None):
            nonlocal cookie
            conn = HTTPConnection('127.0.0.1', http.server_port, timeout=30)
            sent = dict(headers or {})
            if cookie: sent['Cookie'] = cookie
            conn.request(method, path, body=json.dumps(body) if body is not None else None, headers=sent)
            response = conn.getresponse()
            if response.getheader('Set-Cookie'): cookie=response.getheader('Set-Cookie').split(';')[0]
            result=(response.status,response.read());conn.close();return result
        headers={'Content-Type':'application/json','X-Bank-Client':'local-ui'}
        def post(command, **body):
            body.setdefault('request_id',str(uuid.uuid4()))
            status,payload=request('POST','/api/'+command,body,headers)
            return status,json.loads(payload)
        try:
            self.assertEqual(request('GET','/')[0],200)
            self.assertEqual(request('GET','/api/accounts')[0],401)
            status,payload=request('POST','/api/auth/setup',{'username':'httpadmin','password':'Temporary-Test-Admin-2027'},headers)
            self.assertEqual(status,200,payload)
            headers['X-CSRF-Token']=json.loads(payload)['csrf']
            self.assertEqual(request('GET','/server.py')[0],404)
            self.assertEqual(request('GET','/api/accounts',headers={'Host':'attacker.invalid'})[0],403)
            bad=dict(headers,Origin='https://attacker.invalid')
            self.assertEqual(request('POST','/api/create',{},bad)[0],403)
            self.assertEqual(request('POST','/api/create',{'number':'123456','type':'savings'},headers)[0],400)
            self.assertEqual(post('create',number='123456',type='savings')[0],200)
            self.assertEqual(post('create',number='654321',type='credit')[0],200)
            self.assertEqual(post('deposit',number='123456',amount='100')[0],200)
            key='http-transfer-test'
            self.assertEqual(post('transfer',number='123456',target='654321',amount='10',request_id=key)[0],200)
            status,replay=post('transfer',number='123456',target='654321',amount='10',request_id=key)
            self.assertEqual(status,200);self.assertTrue(replay['replayed'])
            self.assertEqual(post('transfer',number='123456',target='654321',amount='11',request_id=key)[0],409)
            self.assertTrue(json.loads(request('GET','/api/receipt?request_id='+key)[1])['found'])
            self.assertEqual(json.loads(request('GET','/api/history?number=654321')[1])['total'],2)
            self.assertEqual(request('GET','/api/accounts?q=abc')[0],400)
            self.assertEqual(request('GET','/api/history?page=0')[0],400)
            self.invariant()
        finally:
            http.shutdown();thread.join(timeout=5);http.server_close()

class AuthTests(unittest.TestCase):
    tearDown = BankTests.tearDown
    run_core = BankTests.run_core
    state = BankTests.state
    balance = BankTests.balance
    invariant = BankTests.invariant
    ADMIN_PASSWORD = 'Temporary-Admin-Password-2027'
    ALICE_PASSWORD = 'Temporary-Alice-Password-2027'
    BOB_PASSWORD = 'Temporary-Bob-Password-2027'

    def setUp(self):
        BankTests.setUp(self)
        self.run_core('init')
        self.auth = server.Auth(self.data)
        self.admin = self.auth.create('admin',self.ADMIN_PASSWORD,setup=True)
        self.alice = self.auth.create('alice',self.ALICE_PASSWORD)
        self.bob = self.auth.create('bob',self.BOB_PASSWORD)

    def test_hashes_are_salted_and_no_plaintext_is_stored(self):
        from auth import hash_password,verify_password
        one=hash_password(self.ALICE_PASSWORD);two=hash_password(self.ALICE_PASSWORD)
        self.assertNotEqual(one,two)
        self.assertTrue(verify_password(self.ALICE_PASSWORD,one))
        self.assertFalse(verify_password('incorrect-secret',one))
        with connection(self.data) as db:
            hashes=[row[0] for row in db.execute('SELECT password_hash FROM users')]
        self.assertTrue(all(item.startswith('scrypt$131072$8$1$') for item in hashes))
        self.assertNotIn(self.ADMIN_PASSWORD.encode(),self.data.read_bytes())

    def test_session_token_storage_logout_and_restart(self):
        token,state=self.auth.login('ALICE',self.ALICE_PASSWORD)
        self.assertEqual(state['user']['id'],self.alice['id'])
        with connection(self.data) as db:
            saved=db.execute('SELECT token_hash FROM sessions').fetchone()[0]
        self.assertNotEqual(saved,token)
        self.assertIsNotNone(server.Auth(self.data).session(token))
        self.auth.logout(token)
        self.assertIsNone(self.auth.session(token))

    def test_idle_and_absolute_session_expiry(self):
        for column in ['expires_at','last_seen']:
            token,_=self.auth.login('alice',self.ALICE_PASSWORD)
            with connection(self.data) as db:db.execute('UPDATE sessions SET '+column+'=0')
            self.assertIsNone(self.auth.session(token))

    def test_change_password_revokes_all_sessions(self):
        one,_=self.auth.login('alice',self.ALICE_PASSWORD)
        two,_=self.auth.login('alice',self.ALICE_PASSWORD)
        self.auth.change_password(self.alice,self.ALICE_PASSWORD,'New-Alice-Password-2027')
        self.assertIsNone(self.auth.session(one));self.assertIsNone(self.auth.session(two))
        with self.assertRaises(server.AuthError):self.auth.login('alice',self.ALICE_PASSWORD)
        self.assertIsNotNone(self.auth.login('alice','New-Alice-Password-2027'))

    def test_login_attempt_limit_is_persistent(self):
        for _ in range(5):
            with self.assertRaises(server.AuthError) as caught:self.auth.login('alice','Wrong-Password-2027')
            self.assertEqual(caught.exception.status,401)
        with self.assertRaises(server.AuthError) as caught:server.Auth(self.data).login('alice',self.ALICE_PASSWORD)
        self.assertEqual(caught.exception.status,429)

    def test_signup_cannot_elevate_and_setup_is_once_only(self):
        with self.assertRaises(server.AuthError):self.auth.create('intruder','Temporary-Intruder-2027',role='admin')
        with self.assertRaises(server.AuthError):self.auth.create('otheradmin','Temporary-Other-Admin-2027',setup=True)
        with self.assertRaises(server.AuthError):self.auth.create('otheradmin','Temporary-Other-Admin-2027',actor=self.alice,role='admin')
        forged={**self.alice,'role':'admin'}
        with self.assertRaises(server.AuthError):self.auth.users(forged)

    def test_normal_user_sees_only_owned_accounts_and_summary(self):
        self.run_core('create','123456','savings',actor=self.alice['id'])
        self.run_core('create','654321','credit',actor=self.bob['id'])
        self.run_core('deposit','123456','100',actor=self.alice['id'])
        self.run_core('deposit','654321','200',actor=self.bob['id'])
        alice=self.run_core('list',1,'','all',actor=self.alice['id'])
        self.assertEqual((alice['total'],alice['net']),(1,'100.00'))
        self.assertEqual(alice['accounts'][0]['owner_id'],self.alice['id'])
        admin=self.run_core('list',1,'','all',actor=self.admin['id'])
        self.assertEqual((admin['total'],admin['net']),(2,'300.00'))
        self.invariant()

    def test_cpp_rejects_other_owner_even_when_arguments_are_modified(self):
        self.run_core('create','123456','savings',actor=self.alice['id'])
        self.assertEqual(self.run_core('show','123456',actor='0',valid=False)['code'],'unauthenticated')
        for command,args in [('deposit',['123456','1']),('withdraw',['123456','1']),('delete',['123456']),('show',['123456']),('history',[1,'123456'])]:
            result=self.run_core(command,*args,actor=self.bob['id'],valid=False)
            self.assertEqual(result['code'],'forbidden')
        result=self.run_core('create','654321','savings',self.alice['id'],actor=self.bob['id'],valid=False)
        self.assertEqual(result['code'],'forbidden')
        self.invariant()

    def test_transfer_receipts_hide_counterparty_balance(self):
        self.run_core('create','123456','savings',actor=self.alice['id'])
        self.run_core('create','654321','savings',actor=self.bob['id'])
        self.run_core('deposit','123456','100',actor=self.alice['id'])
        bob_deposit=self.run_core('deposit','654321','7',actor=self.bob['id'])
        sent=self.run_core('transfer','123456','654321','10',actor=self.alice['id'],request_id='private-transfer-test')
        self.assertEqual(sent['transaction']['balance'],'90.00')
        self.assertIsNone(sent['transaction']['target_balance'])
        incoming=self.run_core('receipt','private-transfer-test',actor=self.bob['id'])['transaction']
        self.assertIsNone(incoming['balance']);self.assertEqual(incoming['target_balance'],'17.00')
        admin=self.run_core('receipt','private-transfer-test',actor=self.admin['id'])['transaction']
        self.assertEqual((admin['balance'],admin['target_balance']),('90.00','17.00'))
        result=self.run_core('receipt',bob_deposit['transaction']['request_id'],actor=self.alice['id'],valid=False)
        self.assertEqual(result['code'],'forbidden')
        replay=self.run_core('transfer','123456','654321','10',actor=self.alice['id'],request_id='private-transfer-test')
        self.assertTrue(replay['replayed']);self.assertIsNone(replay['transaction']['target_balance'])
        self.invariant()

    def test_disable_revokes_sessions_and_cpp_authority(self):
        token,_=self.auth.login('alice',self.ALICE_PASSWORD)
        self.run_core('create','123456','savings',actor=self.alice['id'])
        self.auth.disable(self.admin,self.alice['id'],True)
        self.assertIsNone(self.auth.session(token))
        result=self.run_core('show','123456',actor=self.alice['id'],valid=False)
        self.assertEqual(result['code'],'unauthenticated')
        self.auth.disable(self.admin,self.alice['id'],False)
        self.auth.login('alice',self.ALICE_PASSWORD)
        self.assertEqual(self.run_core('show','123456',actor=self.alice['id'])['balance'],'0.00')
        with self.assertRaises(server.AuthError):self.auth.disable(self.admin,self.admin['id'],True)

    def test_account_assignment_preserves_balance_and_records_audit(self):
        self.run_core('create','123456','savings',actor=self.admin['id'])
        self.run_core('deposit','123456','42.50',actor=self.admin['id'])
        self.run_core('assign','123456',self.alice['id'],actor=self.bob['id'],valid=False)
        self.run_core('assign','123456',self.alice['id'],actor=self.admin['id'])
        self.assertEqual(self.run_core('show','123456',actor=self.alice['id'])['balance'],'42.50')
        self.run_core('assign','123456',self.alice['id'],actor=self.admin['id'])
        with connection(self.data) as db:self.assertEqual(db.execute('SELECT count(*) FROM account_assignments').fetchone()[0],1)
        self.invariant()

    def test_http_requires_cookie_csrf_and_honors_roles(self):
        http=HTTPServer(('127.0.0.1',0),server.make_handler(self.data))
        thread=threading.Thread(target=http.serve_forever,daemon=True);thread.start()
        def request(method,path,body=None,token='',csrf='',extra=None):
            headers={'Content-Type':'application/json','X-Bank-Client':'local-ui'}
            if token:headers['Cookie']='bank_session_'+str(http.server_port)+'='+token
            if csrf:headers['X-CSRF-Token']=csrf
            headers.update(extra or {})
            conn=HTTPConnection('127.0.0.1',http.server_port,timeout=30)
            conn.request(method,path,body=json.dumps(body or {}) if method=='POST' else None,headers=headers)
            response=conn.getresponse();status=response.status;cookie=response.getheader('Set-Cookie');csp=response.getheader('Content-Security-Policy');payload=response.read();conn.close()
            return status,json.loads(payload) if path!='/' else payload,cookie,csp
        try:
            self.assertEqual(request('GET','/api/accounts')[0],401)
            status,html,_,csp=request('GET','/')
            self.assertEqual(status,200);self.assertIn("'nonce-",csp);self.assertNotIn("script-src 'unsafe-inline'",csp)
            status,login,cookie,_=request('POST','/api/auth/login',{'username':'alice','password':self.ALICE_PASSWORD})
            self.assertEqual(status,200)
            self.assertIn('HttpOnly',cookie);self.assertIn('SameSite=Strict',cookie)
            token=cookie.split('=',1)[1].split(';')[0];csrf=login['csrf']
            body={'number':'123456','type':'savings','request_id':'http-owned-account'}
            self.assertEqual(request('POST','/api/create',body,token=token)[0],403)
            self.assertEqual(request('POST','/api/create',body,token=token,csrf='é')[0],403)
            self.assertEqual(request('POST','/api/create',body,token=token,csrf=csrf)[0],200)
            self.assertEqual(request('GET','/api/users',token=token)[0],403)
            self.assertEqual(request('POST','/api/users/create',{'username':'fakeadmin','password':'Temporary-Fake-Admin-2027','role':'admin'},token,csrf)[0],403)
            self.assertEqual(request('GET','/api/accounts',token=token,extra={'X-User-ID':self.bob['id']})[0],401)
            self.assertEqual(request('POST','/api/auth/logout',{},token,csrf)[0],200)
            self.assertEqual(request('GET','/api/accounts',token=token)[0],401)
        finally:http.shutdown();thread.join(timeout=5);http.server_close()


if __name__ == '__main__':
    unittest.main(verbosity=2)
