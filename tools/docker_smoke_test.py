#!/usr/bin/env python3
"""Smoke test for the hyper-derp container image.

Runs the image the way docs/packaging.md tells operators to, and checks
what an operator would notice first:

  1. Under Docker's stock seccomp profile (io_uring blocked) the daemon
     exits non-zero instead of idling with dead workers.
  2. Under dist/docker/seccomp.json, DERP mode serves /health, answers
     `hdcli show status`, relays traffic with zero loss, and stops
     cleanly on `docker stop`.
  3. `mode: wireguard` starts and answers `hdcli wg show`.
  4. The web UI logs in (env password in DERP mode, the generated
     password from the log in wireguard mode) and serves status.

Usage:
  tools/docker_smoke_test.py IMAGE [--seccomp dist/docker/seccomp.json]
"""

import argparse
import http.cookiejar
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

REPO = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_SECCOMP = REPO / 'dist' / 'docker' / 'seccomp.json'
_ANSI = re.compile(r'\x1b\[[0-9;]*m')
_GENERATED_PW = re.compile(r'web ui: initial password: (\S+)')
_WEB_PASSWORD = 'smoke-test-password'

_WG_CONFIG = """\
mode: wireguard
wg_relay:
  port: 51820
  roster_path: /var/lib/hyper-derp/wg-roster
log_level: info
web_ui:
  bind: 0.0.0.0
  password_file: /var/lib/hyper-derp/web-ui.passwd
einheit:
  ctl_endpoint: ipc:///tmp/einheit/hd-relay.ctl
  pub_endpoint: ipc:///tmp/einheit/hd-relay.pub
"""


class SmokeError(AssertionError):
  """A smoke check failed."""


def run(cmd, check=True, timeout=120):
  """Runs a command, returning CompletedProcess with text output."""
  proc = subprocess.run(cmd, capture_output=True, text=True,
                        timeout=timeout, check=False)
  if check and proc.returncode != 0:
    raise SmokeError(f'{" ".join(cmd)} -> rc={proc.returncode}\n'
                     f'{proc.stdout}{proc.stderr}')
  return proc


def strip_ansi(text):
  """Removes terminal colour codes from einheit table output."""
  return _ANSI.sub('', text)


def parse_table(text):
  """Parses einheit's two-column `field value` table into a dict."""
  out = {}
  for line in strip_ansi(text).splitlines():
    parts = line.split()
    if len(parts) == 2 and parts[0] != 'field':
      out[parts[0]] = parts[1]
  return out


def parse_scale_result(stdout):
  """Extracts the JSON object derp-scale-test prints with --json."""
  start = stdout.find('{')
  end = stdout.rfind('}')
  if start < 0 or end < start:
    raise SmokeError(f'no JSON in derp-scale-test output:\n{stdout}')
  return json.loads(stdout[start:end + 1])


def check_scale_result(result, min_messages=1000):
  """Raises unless every peer connected and nothing was lost."""
  if result.get('connect_failed', 1) != 0:
    raise SmokeError(f'peers failed to connect: {result}')
  sent = result.get('messages_sent', 0)
  if sent < min_messages:
    raise SmokeError(f'only {sent} messages sent: {result}')
  if result.get('messages_recv') != sent:
    raise SmokeError(f'message loss: {result}')


def wait_for(predicate, timeout, interval=0.2, clock=time.monotonic,
             sleep=time.sleep):
  """Polls predicate() until truthy; returns its value or None."""
  deadline = clock() + timeout
  while True:
    value = predicate()
    if value:
      return value
    if clock() >= deadline:
      return None
    sleep(interval)


class Container:
  """A detached test container, removed on exit."""

  def __init__(self, image, name, args=(), cmd=(), runner=run):
    self.name = name
    self._runner = runner
    runner(['docker', 'rm', '-f', name], check=False)
    runner(['docker', 'run', '-d', '--name', name, *args, image, *cmd])

  def __enter__(self):
    return self

  def __exit__(self, *exc):
    self._runner(['docker', 'rm', '-f', self.name], check=False)

  def logs(self):
    """Returns combined stdout/stderr of the container."""
    p = self._runner(['docker', 'logs', self.name], check=False)
    return p.stdout + p.stderr

  def state(self):
    """Returns (running, exit_code)."""
    p = self._runner(['docker', 'inspect', '-f',
                      '{{.State.Running}} {{.State.ExitCode}}',
                      self.name])
    running, code = p.stdout.split()
    return running == 'true', int(code)

  def exec(self, *cmd):
    """Runs a command inside the container."""
    return self._runner(['docker', 'exec', self.name, *cmd])

  def host_port(self, container_port):
    """Returns the host port published for container_port/tcp."""
    p = self._runner(['docker', 'port', self.name,
                      f'{container_port}/tcp'])
    return int(p.stdout.split()[0].rsplit(':', 1)[1])


def generated_password(logs):
  """The web UI password a first start logged, or None."""
  m = _GENERATED_PW.search(logs)
  return m.group(1) if m else None


def web_status(base, password, opener=None):
  """Logs into the web UI at `base` and returns /api/status.

  Raises:
    SmokeError: if login or the status call fails.
  """
  if opener is None:
    opener = urllib.request.build_opener(
        urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))
  req = urllib.request.Request(
      base + '/api/login', method='POST',
      data=json.dumps({'password': password}).encode(),
      headers={'Content-Type': 'application/json'})
  try:
    with opener.open(req, timeout=10) as resp:
      login = json.load(resp)
    with opener.open(base + '/api/status', timeout=10) as resp:
      status = json.load(resp)
  except (urllib.error.URLError, OSError, ValueError) as e:
    raise SmokeError(f'web UI at {base}: {e}') from e
  if not login.get('csrf'):
    raise SmokeError(f'web UI login returned no CSRF token: {login}')
  return status


def web_status_when_up(base, password, timeout=20):
  """web_status, retried until the UI answers or `timeout` ends."""
  last = []

  def attempt():
    try:
      return web_status(base, password)
    except SmokeError as e:
      last[:] = [e]
      return None

  status = wait_for(attempt, timeout=timeout, interval=0.5)
  if status is None:
    raise last[0] if last else SmokeError(f'web UI at {base} timed out')
  return status


def http_ok(url):
  """Returns the body if url answers 200, else None."""
  try:
    with urllib.request.urlopen(url, timeout=2) as resp:
      return resp.read().decode() if resp.status == 200 else None
  except (urllib.error.URLError, ConnectionError, OSError):
    return None


def test_default_seccomp_fails_fast(image):
  """io_uring blocked -> the daemon must exit non-zero, not idle."""
  with Container(image, 'hd-smoke-noseccomp') as c:
    exited = wait_for(lambda: not c.state()[0], timeout=15)
    running, code = c.state()
    if not exited or running:
      raise SmokeError('daemon kept running with io_uring blocked:\n'
                       + c.logs())
    if code == 0:
      raise SmokeError('daemon exited 0 with io_uring blocked:\n'
                       + c.logs())
    if 'ring init failed' not in c.logs():
      raise SmokeError('expected "ring init failed" in logs:\n'
                       + c.logs())


def test_derp_mode(image, seccomp):
  """Health, CLI, data path and clean stop in the default config."""
  args = ['--security-opt', f'seccomp={seccomp}',
          '-e', f'HD_WEB_UI_PASSWORD={_WEB_PASSWORD}',
          '-p', '127.0.0.1::3340', '-p', '127.0.0.1::9100',
          '-p', '127.0.0.1::8080']
  with Container(image, 'hd-smoke-derp', args) as c:
    metrics = c.host_port(9100)
    body = wait_for(lambda: http_ok(f'http://127.0.0.1:{metrics}/health'),
                    timeout=20)
    if not body or json.loads(body).get('status') != 'ok':
      raise SmokeError(f'/health not ok ({body!r}):\n' + c.logs())

    status = parse_table(c.exec('hdcli', 'show', 'status').stdout)
    if status.get('status') != 'ok':
      raise SmokeError(f'hdcli show status: {status}')

    web = web_status_when_up(f'http://127.0.0.1:{c.host_port(8080)}',
                             _WEB_PASSWORD)
    if web.get('mode') != 'derp':
      raise SmokeError(f'web UI status: {web}')

    derp = c.host_port(3340)
    scale = run(['docker', 'run', '--rm', '--network', 'host',
                 '--entrypoint', 'derp-scale-test', image,
                 '--host', '127.0.0.1', '--port', str(derp),
                 '--peers', '4', '--active-pairs', '2',
                 '--msg-size', '1400', '--duration', '3',
                 '--rate-mbps', '50', '--json'], timeout=60)
    check_scale_result(parse_scale_result(scale.stdout))

    start = time.monotonic()
    run(['docker', 'stop', '-t', '10', c.name])
    took = time.monotonic() - start
    _, code = c.state()
    if code != 0 or took > 8:
      raise SmokeError(f'docker stop: exit={code} after {took:.1f}s\n'
                       + c.logs())


def test_wireguard_mode(image, seccomp):
  """wireguard mode starts and the CLI reaches it."""
  with tempfile.TemporaryDirectory() as d:
    cfg = pathlib.Path(d) / 'hyper-derp.yaml'
    cfg.write_text(_WG_CONFIG)
    cfg.chmod(0o644)
    args = ['--security-opt', f'seccomp={seccomp}',
            '-p', '127.0.0.1::8080',
            '-v', f'{cfg}:/etc/hyper-derp/hyper-derp.yaml:ro']
    with Container(image, 'hd-smoke-wg', args) as c:
      if not wait_for(lambda: 'wg-relay listening' in c.logs(),
                      timeout=20):
        raise SmokeError('wg relay did not start:\n' + c.logs())
      show = parse_table(c.exec('hdcli', 'wg', 'show').stdout)
      if show.get('port') != '51820':
        raise SmokeError(f'hdcli wg show: {show}')
      # The UI starts after the relay is listening (password
      # hashing takes a moment), so wait for its log line rather
      # than reading the logs once.
      password = wait_for(lambda: generated_password(c.logs()),
                          timeout=20)
      if not password:
        raise SmokeError('no generated web UI password in logs:\n' +
                         c.logs())
      web = web_status_when_up(f'http://127.0.0.1:{c.host_port(8080)}',
                               password)
      if web.get('mode') != 'wireguard':
        raise SmokeError(f'web UI status: {web}')


def main(argv=None):
  """CLI entry point."""
  parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
  parser.add_argument('image')
  parser.add_argument('--seccomp', type=pathlib.Path,
                      default=DEFAULT_SECCOMP)
  args = parser.parse_args(argv)
  seccomp = args.seccomp.resolve()

  checks = [
      ('default seccomp fails fast',
       lambda: test_default_seccomp_fails_fast(args.image)),
      ('derp mode', lambda: test_derp_mode(args.image, seccomp)),
      ('wireguard mode', lambda: test_wireguard_mode(args.image, seccomp)),
  ]
  failed = 0
  for name, check in checks:
    try:
      check()
      print(f'PASS  {name}')
    except (SmokeError, subprocess.TimeoutExpired) as e:
      failed += 1
      print(f'FAIL  {name}\n{e}', file=sys.stderr)
  return 1 if failed else 0


if __name__ == '__main__':
  sys.exit(main())
