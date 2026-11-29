"""Unit tests for gen_seccomp_profile."""

import io
import json
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import gen_seccomp_profile as gen  # noqa: E402


def _upstream():
  return {
      'defaultAction': 'SCMP_ACT_ERRNO',
      'defaultErrnoRet': 1,
      'syscalls': [
          {'names': ['accept', 'read'], 'action': 'SCMP_ACT_ALLOW'},
          {'names': ['bpf'], 'action': 'SCMP_ACT_ALLOW',
           'includes': {'caps': ['CAP_BPF']}},
      ],
  }


class AddIoUringTest(unittest.TestCase):
  """Tests for add_io_uring."""

  def test_appends_unconditional_allow_rule(self):
    out = gen.add_io_uring(_upstream())
    rule = out['syscalls'][-1]
    self.assertEqual(rule['names'], list(gen.IO_URING_SYSCALLS))
    self.assertEqual(rule['action'], 'SCMP_ACT_ALLOW')
    self.assertNotIn('includes', rule)
    self.assertIn(gen.UPSTREAM_TAG, rule['comment'])

  def test_keeps_upstream_rules_and_defaults(self):
    upstream = _upstream()
    out = gen.add_io_uring(upstream)
    self.assertEqual(out['syscalls'][:2], upstream['syscalls'])
    self.assertEqual(out['defaultAction'], 'SCMP_ACT_ERRNO')
    self.assertEqual(out['defaultErrnoRet'], 1)

  def test_does_not_mutate_input(self):
    upstream = _upstream()
    before = json.dumps(upstream, sort_keys=True)
    gen.add_io_uring(upstream)
    self.assertEqual(json.dumps(upstream, sort_keys=True), before)

  def test_idempotent(self):
    once = gen.add_io_uring(_upstream())
    twice = gen.add_io_uring(once)
    self.assertEqual(once, twice)

  def test_conditional_upstream_rule_does_not_count(self):
    upstream = _upstream()
    upstream['syscalls'].append({
        'names': list(gen.IO_URING_SYSCALLS),
        'action': 'SCMP_ACT_ALLOW',
        'includes': {'caps': ['CAP_SYS_ADMIN']},
    })
    out = gen.add_io_uring(upstream)
    self.assertEqual(len(out['syscalls']), len(upstream['syscalls']) + 1)

  def test_rejects_allow_by_default_profile(self):
    upstream = _upstream()
    upstream['defaultAction'] = 'SCMP_ACT_ALLOW'
    with self.assertRaises(gen.ProfileError):
      gen.add_io_uring(upstream)

  def test_rejects_missing_syscalls(self):
    with self.assertRaises(gen.ProfileError):
      gen.add_io_uring({'defaultAction': 'SCMP_ACT_ERRNO'})


class FetchTest(unittest.TestCase):
  """Tests for fetch."""

  def test_formats_url_with_tag(self):
    seen = {}

    def opener(url, timeout):
      seen['url'] = url
      seen['timeout'] = timeout
      return io.BytesIO(json.dumps(_upstream()).encode())

    self.assertEqual(gen.fetch('seccomp/v9.9.9', opener), _upstream())
    self.assertEqual(
        seen['url'], 'https://raw.githubusercontent.com/moby/profiles/'
        'seccomp/v9.9.9/seccomp/default.json')


class MainTest(unittest.TestCase):
  """Tests for main."""

  def test_offline_input_writes_output(self):
    with tempfile.TemporaryDirectory() as d:
      src = pathlib.Path(d) / 'in.json'
      dst = pathlib.Path(d) / 'out.json'
      src.write_text(json.dumps(_upstream()))
      self.assertEqual(
          gen.main(['--input', str(src), '--output', str(dst)]), 0)
      out = json.loads(dst.read_text())
      self.assertEqual(out['syscalls'][-1]['names'],
                       list(gen.IO_URING_SYSCALLS))

  def test_bad_profile_returns_error(self):
    with tempfile.TemporaryDirectory() as d:
      src = pathlib.Path(d) / 'in.json'
      dst = pathlib.Path(d) / 'out.json'
      src.write_text(json.dumps({'defaultAction': 'SCMP_ACT_ALLOW'}))
      self.assertEqual(
          gen.main(['--input', str(src), '--output', str(dst)]), 1)
      self.assertFalse(dst.exists())


if __name__ == '__main__':
  unittest.main()
