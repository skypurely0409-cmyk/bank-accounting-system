"""运行：python3 test_bank.py；所有测试数据均在临时目录中。"""
import concurrent.futures
from http.client import HTTPConnection
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import unittest
from http.server import HTTPServer

ROOT = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('bank_server', ROOT / 'server.py')
server = importlib.util.module_from_spec(spec)
spec.loader.exec_module(server)
if os.environ.get('BANK_TEST_EXE'):
    server.EXE = Path(os.environ['BANK_TEST_EXE']).resolve()
else:
    server.build()


class BankTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.data = Path(self.temp.name) / 'accounts.db'

    def tearDown(self):
        self.temp.cleanup()

    def run_core(self, command, *args, valid=True):
        result = subprocess.run([str(server.EXE), '--api', str(self.data), command, *map(str, args)],
                                text=True, capture_output=True, encoding='utf-8', timeout=30)
        self.assertNotIn('Sanitizer', result.stderr)
        self.assertEqual(result.returncode, 0 if valid else 1, result.stderr)
        return json.loads(result.stdout) if valid else result.stderr

    def state(self, page=1, query='', kind='all'):
        return self.run_core('list', page, query, kind)

    def test_validation_and_duplicates(self):
        for number in ['12', '-123456', '012345', '1234567890123', 'abcdef', '１２３４５６']:
            self.run_core('create', number, 'savings', valid=False)
        self.run_core('create', '123456', 'savings')
        self.run_core('create', '123456', 'credit', valid=False)
        self.run_core('create', '123457', 'invalid', valid=False)
        self.assertEqual(self.state()['total'], 1)
        for value in ['0', '-100', '0.001', '1e2', '1.2.3', 'NaN', 'Infinity', '90000000000.01', '999999999999999999999999999999']:
            self.run_core('deposit', '123456', value, valid=False)
            self.run_core('withdraw', '123456', value, valid=False)
        self.assertEqual(self.state()['accounts'][0]['balance'], '0.00')

    def test_savings_and_precise_cents(self):
        self.run_core('create', '123456', 'savings')
        self.run_core('deposit', '123456', '0.10')
        self.run_core('deposit', '123456', '0.20')
        self.assertEqual(self.state()['accounts'][0]['balance'], '0.30')
        self.run_core('withdraw', '123456', '0.31', valid=False)
        self.run_core('delete', '123456', valid=False)
        self.run_core('withdraw', '123456', '0.30')
        self.run_core('delete', '123456')
        self.assertEqual(self.state()['total'], 0)

    def test_credit_and_repayment(self):
        self.run_core('create', '123456789012', 'credit')
        self.run_core('deposit', '123456789012', '1000')
        self.assertEqual(self.state()['accounts'][0]['allowance'], '50.00')
        self.run_core('withdraw', '123456789012', '1050')
        account = self.state()['accounts'][0]
        self.assertEqual((account['balance'], account['allowance'], account['available']), ('-50.00', '0.00', '0.00'))
        self.assertEqual(self.state()['debt'], '50.00')
        self.run_core('withdraw', '123456789012', '0.01', valid=False)
        self.run_core('delete', '123456789012', valid=False)
        self.run_core('deposit', '123456789012', '50')
        self.run_core('delete', '123456789012')

    def test_credit_tier_boundaries(self):
        for index, (funds, allowance) in enumerate([
            ('10000', '500.00'), ('10000.01', '750.00'), ('100000', '7500.00'),
            ('100000.01', '10000.00'), ('200000', '20000.00'), ('200000.01', '30000.00')]):
            number = str(100000 + index)
            self.run_core('create', number, 'credit')
            self.run_core('deposit', number, funds)
            account = self.state(query=number)['accounts'][0]
            self.assertEqual(account['allowance'], allowance)
            self.run_core('withdraw', number, account['available'])

    def test_balance_upper_bound(self):
        self.run_core('create', '123456', 'savings')
        self.run_core('deposit', '123456', '90000000000')
        self.run_core('deposit', '123456', '0.01', valid=False)
        self.assertEqual(self.state()['accounts'][0]['balance'], '90000000000.00')

    def test_more_than_ten_thousand_accounts(self):
        self.data.write_text('BANK_V2\n' + ''.join(f'{100000+i} savings 0\n' for i in range(10050)), encoding='utf-8')
        self.run_core('create', '999999999999', 'credit')
        self.run_core('deposit', '999999999999', '1.23')
        state = self.state(page=1006)
        self.assertEqual((state['total'], state['pages'], len(state['accounts'])), (10051, 1006, 1))
        self.assertEqual(state['accounts'][0]['balance'], '1.23')
        self.assertEqual(self.state(kind='credit')['matched'], 1)
        self.assertEqual(self.state(query='999999')['matched'], 1)
        self.assertEqual(self.state(page=999999)['page'], 1006)

    def test_corrupt_data_not_overwritten(self):
        for contents in ['broken data', 'BANK_V2\n123456 savings -1\n',
                         'BANK_V2\n123456 savings 0\n123456 credit 0\n']:
            self.data.write_text(contents, encoding='utf-8')
            self.run_core('create', '654321', 'credit', valid=False)
            self.assertEqual(self.data.read_text(encoding='utf-8'), contents)

    def test_windows_newlines(self):
        self.data.write_bytes(b'BANK_V2\r\n123456 savings 20\r\n')
        self.assertEqual(self.state()['accounts'][0]['balance'], '0.20')
        self.run_core('deposit', '123456', '0.10')
        self.assertEqual(self.state()['accounts'][0]['balance'], '0.30')

    def test_save_failure_keeps_previous_data(self):
        self.run_core('create', '123456', 'savings')
        before = self.data.read_bytes()
        Path(str(self.data) + '.tmp').mkdir()
        self.run_core('deposit', '123456', '100', valid=False)
        self.assertEqual(self.data.read_bytes(), before)

    def test_console_persistence_and_eof(self):
        result = subprocess.run([str(server.EXE), str(self.data)], input='1\n1\n123456\n3\n123456\n1.25\n0\n',
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(self.state()['accounts'][0]['balance'], '1.25')
        result = subprocess.run([str(server.EXE), str(self.data)], input='x\n1\n', capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0)
        self.assertIn('再见', result.stdout)

    def test_service_lock(self):
        first = server.lock_data(self.data)
        try:
            with self.assertRaises(RuntimeError):
                server.lock_data(self.data)
        finally:
            first.close()
        second = server.lock_data(self.data)
        second.close()

    def test_http_integration_and_serialized_writes(self):
        http = HTTPServer(('127.0.0.1', 0), server.make_handler(self.data))
        thread = threading.Thread(target=http.serve_forever, daemon=True)
        thread.start()
        def request(method, path, body=None, headers=None):
            conn = HTTPConnection('127.0.0.1', http.server_port, timeout=30)
            payload = json.dumps(body) if body is not None else None
            conn.request(method, path, body=payload, headers=headers or {})
            response = conn.getresponse()
            result = (response.status, response.read())
            conn.close()
            return result
        headers = {'Content-Type':'application/json', 'X-Bank-Client':'local-ui'}
        try:
            status, html = request('GET', '/')
            self.assertEqual(status, 200)
            self.assertIn('银行账户管理系统'.encode(), html)
            self.assertEqual(request('GET', '/server.py')[0], 404)
            self.assertEqual(request('GET', '/api/accounts', headers={'Host':'attacker.invalid'})[0], 403)
            self.assertEqual(request('POST', '/api/create', {'number':'123456','type':'savings'})[0], 403)
            bad_origin = dict(headers, Origin='https://attacker.invalid')
            self.assertEqual(request('POST', '/api/create', {'number':'123456','type':'savings'}, bad_origin)[0], 403)
            self.assertEqual(request('POST', '/api/create', {'number':'123456','type':'savings'}, headers)[0], 200)
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                results = list(pool.map(lambda _: request('POST', '/api/deposit', {'number':'123456','amount':'0.01'}, headers)[0], range(12)))
            self.assertEqual(results, [200] * 12)
            state = json.loads(request('GET', '/api/accounts')[1])
            self.assertEqual(state['accounts'][0]['balance'], '0.12')
            self.assertEqual(request('POST', '/api/withdraw', {'number':'123456','amount':'1'}, headers)[0], 400)
            self.assertEqual(request('GET', '/api/accounts?q=abc')[0], 400)
            self.assertEqual(request('GET', '/api/accounts?page=0')[0], 400)
            self.assertEqual(request('POST', '/api/create', [], headers)[0], 400)
        finally:
            http.shutdown()
            thread.join(timeout=5)
            http.server_close()


if __name__ == '__main__':
    unittest.main(verbosity=2)
