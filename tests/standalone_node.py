"""Temporary real device UI, signed in with its disposable loopback endpoint."""
import http.client
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
from urllib.parse import urlencode


class StandaloneNode:
    def __init__(self, binary):
        self.temp = tempfile.TemporaryDirectory(prefix='cb-ui-')
        home = Path(self.temp.name)
        self.process = subprocess.Popen([
            str(binary), '--config', str(home / 'settings.json'), 'serve', '--listen', '127.0.0.1:0',
        ], env={**os.environ, 'HOME': str(home), 'XDG_CONFIG_HOME': str(home),
                'CRANIBOX_NO_MANAGED': '1', 'CRANIBOX_IROH_NO_LOOKUP': '1'}, stdout=subprocess.DEVNULL)
        try:
            endpoint = home / 'ui.endpoint.json'
            for _ in range(200):
                if self.process.poll() is not None:
                    raise RuntimeError('Device UI exited while starting')
                if endpoint.is_file():
                    break
                time.sleep(.05)
            info = json.loads(endpoint.read_text())
            self.address = info['address']
            if not self.address.startswith('127.0.0.1:'):
                raise ValueError('Expected a loopback address')
            self.headers = {}
            status, headers, _ = self.request('GET', '/?' + urlencode({'token': info['token']}))
            if status != 303:
                raise ValueError(f'Unexpected sign-in status {status}')
            self.headers['Cookie'] = headers['set-cookie'].split(';', 1)[0]
            self.html = self.get('/')
            config = re.search(r'window.workspaceWeb=(.*?);</script>', self.html.decode()).group(1)
            self.headers['X-Workspace-CSRF'] = json.loads(config)['csrf']
        except BaseException:
            self.close()
            raise

    def request(self, method, path, body=None):
        connection = http.client.HTTPConnection(self.address, timeout=10)
        try:
            connection.request(method, path, body, {**self.headers, 'Content-Type': 'application/json'})
            response = connection.getresponse()
            return response.status, response.headers, response.read()
        finally:
            connection.close()

    def get(self, path):
        status, _, body = self.request('GET', path)
        if status != 200 or not body:
            raise RuntimeError(f'Failed to load {path} ({status})')
        return body

    def post(self, path, value):
        status, _, body = self.request('POST', path, json.dumps(value))
        return status, json.loads(body)

    def close(self):
        self.process.terminate()
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.temp.cleanup()
