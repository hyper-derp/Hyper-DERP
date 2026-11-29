"""Unit tests for docker_smoke_test helpers (no Docker needed)."""

import io
import json
import pathlib
import subprocess
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import docker_smoke_test as smoke  # noqa: E402

_STATUS = ('\x1b[1m field          value \x1b[22m\n'
           '\x1b[1m status       \x1b[22m  ok    \n'
           '\x1b[1m workers      \x1b[22m  20    \n')


class ParseTest(unittest.TestCase):
  """Tests for the output parsers."""

  def test_parse_table_strips_ansi_and_header(self):
    self.assertEqual(smoke.parse_table(_STATUS),
                     {'status': 'ok', 'workers': '20'})

  def test_parse_scale_result_ignores_surrounding_text(self):
    out = 'connecting...\n{\n  "messages_sent": 5\n}\ntrailer\n'
    self.assertEqual(smoke.parse_scale_result(out), {'messages_sent': 5})

  def test_parse_scale_result_without_json(self):
    with self.assertRaises(smoke.SmokeError):
      smoke.parse_scale_result('connect failed\n')


class WebHelpersTest(unittest.TestCase):
  """Tests for the web UI helpers."""

  def test_generated_password_found(self):
    logs = ('[info] starting\n'
            '[warning] web ui: initial password: abcd-efgh-jkmn-pqrs\n')
    self.assertEqual(smoke.generated_password(logs), 'abcd-efgh-jkmn-pqrs')

  def test_generated_password_missing(self):
    self.assertIsNone(smoke.generated_password('[info] nothing here'))

  def test_web_status_logs_in_then_reads_status(self):
    seen = []

    class Resp(io.BytesIO):
      def __enter__(self):
        return self

      def __exit__(self, *exc):
        return False

    class Opener:
      def open(self, req, timeout):
        url = req if isinstance(req, str) else req.full_url
        seen.append(url)
        if url.endswith('/api/login'):
          self_body = json.loads(req.data)
          assert self_body == {'password': 'pw'}
          return Resp(b'{"authenticated": true, "csrf": "x"}')
        return Resp(b'{"mode": "derp"}')

    st = smoke.web_status('http://h:1', 'pw', opener=Opener())
    self.assertEqual(st, {'mode': 'derp'})
    self.assertEqual(seen, ['http://h:1/api/login', 'http://h:1/api/status'])

  def test_web_status_without_csrf_fails(self):
    class Resp(io.BytesIO):
      def __enter__(self):
        return self

      def __exit__(self, *exc):
        return False

    class Opener:
      def open(self, req, timeout):
        return Resp(b'{}')

    with self.assertRaises(smoke.SmokeError):
      smoke.web_status('http://h:1', 'pw', opener=Opener())


class WebStatusWhenUpTest(unittest.TestCase):
  """Tests for web_status_when_up."""

  def test_retries_until_up(self):
    calls = []

    def fake(base, password):
      calls.append(base)
      if len(calls) < 3:
        raise smoke.SmokeError('connection refused')
      return {'mode': 'derp'}

    orig = smoke.web_status
    smoke.web_status = fake
    try:
      self.assertEqual(smoke.web_status_when_up('http://h', 'pw'),
                       {'mode': 'derp'})
    finally:
      smoke.web_status = orig
    self.assertEqual(len(calls), 3)

  def test_gives_up_with_last_error(self):
    def fake(base, password):
      raise smoke.SmokeError('still down')

    orig = smoke.web_status
    smoke.web_status = fake
    try:
      with self.assertRaisesRegex(smoke.SmokeError, 'still down'):
        smoke.web_status_when_up('http://h', 'pw', timeout=0)
    finally:
      smoke.web_status = orig


class CheckScaleResultTest(unittest.TestCase):
  """Tests for check_scale_result."""

  def _ok(self):
    return {'connect_failed': 0, 'messages_sent': 2000,
            'messages_recv': 2000}

  def test_clean_run_passes(self):
    smoke.check_scale_result(self._ok())

  def test_loss_fails(self):
    r = self._ok()
    r['messages_recv'] = 1999
    with self.assertRaises(smoke.SmokeError):
      smoke.check_scale_result(r)

  def test_connect_failure_fails(self):
    r = self._ok()
    r['connect_failed'] = 1
    with self.assertRaises(smoke.SmokeError):
      smoke.check_scale_result(r)

  def test_too_few_messages_fails(self):
    r = self._ok()
    r['messages_sent'] = r['messages_recv'] = 10
    with self.assertRaises(smoke.SmokeError):
      smoke.check_scale_result(r)


class WaitForTest(unittest.TestCase):
  """Tests for wait_for with a fake clock."""

  def setUp(self):
    self.now = 0.0

  def _clock(self):
    return self.now

  def _sleep(self, dt):
    self.now += dt

  def test_returns_first_truthy_value(self):
    values = iter([None, '', 'ready'])
    got = smoke.wait_for(lambda: next(values), timeout=10,
                         clock=self._clock, sleep=self._sleep)
    self.assertEqual(got, 'ready')

  def test_times_out(self):
    got = smoke.wait_for(lambda: None, timeout=1, interval=0.25,
                         clock=self._clock, sleep=self._sleep)
    self.assertIsNone(got)
    self.assertGreaterEqual(self.now, 1)


class FakeRunner:
  """Records commands and returns canned output by argv prefix."""

  def __init__(self, responses=None):
    self.calls = []
    self.responses = responses or {}

  def __call__(self, cmd, check=True, timeout=120):
    del check, timeout
    self.calls.append(cmd)
    for prefix, stdout in self.responses.items():
      if tuple(cmd[:len(prefix)]) == prefix:
        return subprocess.CompletedProcess(cmd, 0, stdout, '')
    return subprocess.CompletedProcess(cmd, 0, '', '')


class ContainerTest(unittest.TestCase):
  """Tests for Container command construction."""

  def test_lifecycle_commands(self):
    fake = FakeRunner()
    with smoke.Container('img:1', 'c1', ['-p', '1:2'], ['--x'],
                         runner=fake):
      pass
    self.assertEqual(fake.calls[0], ['docker', 'rm', '-f', 'c1'])
    self.assertEqual(fake.calls[1],
                     ['docker', 'run', '-d', '--name', 'c1', '-p', '1:2',
                      'img:1', '--x'])
    self.assertEqual(fake.calls[-1], ['docker', 'rm', '-f', 'c1'])

  def test_state_and_host_port(self):
    fake = FakeRunner({
        ('docker', 'inspect'): 'false 1\n',
        ('docker', 'port'): '127.0.0.1:49153\n',
    })
    c = smoke.Container('img', 'c2', runner=fake)
    self.assertEqual(c.state(), (False, 1))
    self.assertEqual(c.host_port(9100), 49153)
    self.assertIn(['docker', 'port', 'c2', '9100/tcp'], fake.calls)


if __name__ == '__main__':
  unittest.main()
