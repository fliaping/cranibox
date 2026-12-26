#!/usr/bin/env python3
"""Check the authenticated viewer route, without printing sign-in or page URLs."""
import argparse
import http.cookiejar
import json
from pathlib import Path
import urllib.parse
import urllib.request


def check(enable=False):
    root = Path.home() / '.config/cranibox-tailremote'
    endpoint = json.loads((root / 'ui.endpoint.json').read_text())
    if endpoint['address'] != '127.0.0.1:9081':
        raise SystemExit('Unexpected control panel address')
    base = 'http://127.0.0.1:9081/'
    client = urllib.request.build_opener(
        urllib.request.ProxyHandler({}),
        urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()),
    )
    html = client.open(base + '?token=' + endpoint['token'], timeout=10).read().decode()
    csrf = json.loads(html.split('window.workspaceWeb=')[1].split(';</script>')[0])['csrf']

    def api(path, body=None):
        request = urllib.request.Request(
            base + 'api/' + path,
            None if body is None else json.dumps(body).encode(),
            headers={'x-workspace-csrf': csrf, 'Content-Type': 'application/json', 'Origin': base[:-1]},
        )
        return json.load(client.open(request, timeout=15))

    caps = 'v1/app/capabilities'
    desktop = next(i for i in api(caps)['items'] if i['id'] == 'desktop')
    if desktop['provider']['kind'] != 'tailremote':
        raise SystemExit('Missing native TailRemote or KDE session. Check the build and the user service.')
    if enable and not desktop['sharing']['enabled']:
        api(caps + '/desktop/enable', {})
    node = json.loads((root / 'peers.json').read_text())['node_id']
    page = api('desktop/page', {'local': True, 'node': node})
    if page['protocol'] != 'tailremote':
        raise SystemExit('Unexpected desktop protocol')
    response = client.open(page['url'], timeout=10)
    url = response.url
    response.close()
    status = json.load(client.open(urllib.parse.urljoin(url, 'api/status'), timeout=10))
    print('TailRemote viewer and status OK')
    print('Displays', [(d.get('id'), d.get('width'), d.get('height')) for d in status['displays']])
    print('Virtual displays', status.get('virtualDisplays'), 'mode switching', status.get('displayModes'))
    return client, url, status


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--enable', action='store_true', help='Enable desktop sharing on first install')
    check(parser.parse_args().enable)
