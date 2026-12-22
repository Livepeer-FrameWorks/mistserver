#!/usr/bin/env python3
"""The player page shows a request's stream name and parameters as data, never as markup or script.

The page is public, and a server may serve it on the host name of its management interface, so markup
taken from a link would run with that interface's session.
"""
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from html.parser import HTMLParser
from controller_capacity_lifecycle_integration import Fixture

f = Fixture(sys.argv[1], None)
success = False


class Tags(HTMLParser):
    def __init__(self):
        super().__init__()
        self.tags, self.attributes, self.script, self.in_script = [], set(), '', False

    def handle_starttag(self, tag, attrs):
        self.tags.append(tag)
        self.in_script = tag == 'script'
        self.attributes.update(name for name, _ in attrs)

    def handle_endtag(self, tag):
        self.in_script = False

    def handle_data(self, data):
        if self.in_script:
            self.script += data


def page(path, headers=None):
    request = urllib.request.Request('http://127.0.0.1:%d%s' % (f.http, path), headers=headers or {})
    try:
        with urllib.request.urlopen(request, timeout=20) as response:
            body = response.read().decode()
    except urllib.error.HTTPError as error:
        raise AssertionError('no player page for %s: HTTP %d' % (path, error.code)) from error
    parsed = Tags()
    parsed.feed(body)
    code = STRING.sub('', parsed.script)
    return code, parsed.tags, parsed.attributes


STRING = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'')
SCRIPT = '</script><script>alert(1)</script>'
q = urllib.parse.quote
try:
    f.start()
    _, tags, attributes = page('/demo.html')
    assert 'script' in tags, 'the player page was not served'
    failures = []
    for name, path, headers in (
            ('forcetype', '/demo.html?forcetype=' + q(SCRIPT), None),
            ('forcePlayer', '/demo.html?forcePlayer=' + q(SCRIPT), None),
            ('any parameter', '/demo.html?x=' + q(SCRIPT), None),
            ('parameter name', '/demo.html?' + q(SCRIPT) + '=1', None),
            ('host', '/demo.html', {'Host': 'a' + SCRIPT}),
            ('attribute in the stream name', '/live+' + q('"><img src=x onerror=alert(1)>') + '.html', None),
            ('script string in the stream name', '/live+' + q("');alert(1);('") + '.html', None),
            ('double-quoted script string in the stream name', '/live+' + q('");alert(1);("') + '.html?t=5', None),
            ('script string in the stream name with a start time', '/live+' + q("');alert(1);('") + '.html?t=5', None),
    ):
        code, got, got_attributes = page(path, headers)
        if got != tags or got_attributes != attributes or 'alert(1)' in code:
            failures.append(name)
    for path in ('/embed_live+%s.js', '/info_live+%s.js'):
        for payload in ('");alert(1);("', "'];alert(1);['", '\nalert(1)\n'):
            url = 'http://127.0.0.1:%d%s' % (f.http, path % q(payload))
            with urllib.request.urlopen(url, timeout=20) as response:
                script = response.read().decode()
            if 'alert(1)' in STRING.sub('', script[-2000:] if 'embed' in path else script):
                failures.append('%s with %r' % (path, payload))
    assert not failures, 'markup or script from the request reached the page: ' + ', '.join(failures)
    print('PASS the player page shows request data as data', flush=True)
    success = True
finally:
    f.close(failed=not success)
