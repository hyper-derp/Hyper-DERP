#!/usr/bin/env python3
"""Generates dist/docker/seccomp.json for the container image.

Docker's default seccomp profile (moby/profiles) has not allowed the
io_uring syscalls since Docker 25, and hyper-derp's data plane is built
on io_uring. This takes the upstream default profile at a pinned tag
and adds exactly io_uring_setup / io_uring_enter / io_uring_register,
so containers keep every other default restriction instead of running
with `seccomp=unconfined`.

Usage:
  tools/gen_seccomp_profile.py                 # fetch pinned upstream
  tools/gen_seccomp_profile.py --input f.json  # offline, local copy
"""

import argparse
import copy
import json
import pathlib
import sys
import urllib.request

UPSTREAM_TAG = 'seccomp/v0.3.0'
UPSTREAM_URL = ('https://raw.githubusercontent.com/moby/profiles/'
                '{tag}/seccomp/default.json')
IO_URING_SYSCALLS = ('io_uring_setup', 'io_uring_enter',
                     'io_uring_register')
DEFAULT_OUTPUT = (pathlib.Path(__file__).resolve().parent.parent /
                  'dist' / 'docker' / 'seccomp.json')
_COMMENT = ('hyper-derp: io_uring data plane. Added to moby/profiles '
            '{tag} by tools/gen_seccomp_profile.py.')


class ProfileError(ValueError):
  """The upstream profile does not have the expected shape."""


def add_io_uring(profile, tag=UPSTREAM_TAG):
  """Returns a copy of `profile` that also allows the io_uring syscalls.

  Args:
    profile: A parsed Docker seccomp profile (dict).
    tag: Upstream tag, recorded in the added rule's comment.

  Returns:
    A new dict; `profile` is not modified.

  Raises:
    ProfileError: If the profile is not deny-by-default or has no
      syscall list, in which case adding an allow rule would be
      meaningless or wrong.
  """
  if profile.get('defaultAction') != 'SCMP_ACT_ERRNO':
    raise ProfileError('expected defaultAction SCMP_ACT_ERRNO, got '
                       f'{profile.get("defaultAction")!r}')
  if not isinstance(profile.get('syscalls'), list):
    raise ProfileError('profile has no syscalls list')
  out = copy.deepcopy(profile)
  for rule in out['syscalls']:
    if rule.get('action') != 'SCMP_ACT_ALLOW':
      continue
    if rule.get('includes') or rule.get('excludes') or rule.get('args'):
      continue
    if set(IO_URING_SYSCALLS) <= set(rule.get('names', ())):
      # Already unconditionally allowed upstream; nothing to add.
      return out
  out['syscalls'].append({
      'names': list(IO_URING_SYSCALLS),
      'action': 'SCMP_ACT_ALLOW',
      'comment': _COMMENT.format(tag=tag),
  })
  return out


def render(profile):
  """Serializes a profile the way it is committed to the repo."""
  return json.dumps(profile, indent=2) + '\n'


def fetch(tag, opener=urllib.request.urlopen):
  """Downloads and parses the upstream default profile at `tag`."""
  with opener(UPSTREAM_URL.format(tag=tag), timeout=30) as resp:
    return json.load(resp)


def main(argv=None):
  """CLI entry point."""
  parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
  parser.add_argument('--input', type=pathlib.Path,
                      help='local upstream default.json (skip download)')
  parser.add_argument('--tag', default=UPSTREAM_TAG,
                      help='moby/profiles tag (default: %(default)s)')
  parser.add_argument('--output', type=pathlib.Path,
                      default=DEFAULT_OUTPUT)
  args = parser.parse_args(argv)

  if args.input:
    upstream = json.loads(args.input.read_text())
  else:
    upstream = fetch(args.tag)
  try:
    profile = add_io_uring(upstream, args.tag)
  except ProfileError as e:
    print(f'error: {e}', file=sys.stderr)
    return 1
  args.output.write_text(render(profile))
  print(f'wrote {args.output}')
  return 0


if __name__ == '__main__':
  sys.exit(main())
