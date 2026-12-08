#!/usr/bin/env python3
"""Check old-keg cleanup in a disposable macOS Homebrew prefix."""

import argparse
from contextlib import closing
import hashlib
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time


class Cancelled(Exception):
    def __init__(self, signum):
        self.signum = signum


class CleanupPending(RuntimeError):
    """A command's process group could not be confirmed stopped."""


def group_running(pgid):
    table = subprocess.check_output(
        ["/bin/ps", "-ax", "-o", "pgid=,stat="], text=True, timeout=3,
    )
    return any(group == str(pgid) and not state.startswith("Z")
               for group, state in map(str.split, table.splitlines()))


def wait_for_group_exit(pgid, seconds):
    deadline = time.monotonic() + seconds
    while group_running(pgid):
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.05)
    return True


def stop_and_reap(child):
    try:
        for signum, grace in ((signal.SIGTERM, 1), (signal.SIGKILL, 3)):
            if not group_running(child.pid):
                break
            try:
                os.killpg(child.pid, signum)
            except (ProcessLookupError, PermissionError):
                if group_running(child.pid):
                    raise
            if wait_for_group_exit(child.pid, grace):
                break
        else:
            raise CleanupPending(f"Process group {child.pid} is still running")
        child.wait(timeout=2)
    except (OSError, subprocess.SubprocessError) as error:
        raise CleanupPending(f"Could not confirm exit of process group {child.pid}") from error


class Runner:
    def __init__(self, workspace, timeout):
        self.workspace = workspace
        self.timeout = timeout
        self.stop_signal = None

    def cancel(self, signum, _frame):
        self.stop_signal = signum

    def check_cancelled(self):
        if self.stop_signal is not None:
            raise Cancelled(self.stop_signal)

    def wait_for_leader(self, child):
        # Keep the leader unreaped while checking and stopping its group. Its
        # PID cannot be reused even if the command exited before its children.
        notice = select.kevent(child.pid, filter=select.KQ_FILTER_PROC,
                               flags=select.KQ_EV_ADD | select.KQ_EV_ONESHOT,
                               fflags=select.KQ_NOTE_EXIT)
        deadline = time.monotonic() + self.timeout
        with closing(select.kqueue()) as queue:
            try:
                queue.control([notice], 0, 0)
            except ProcessLookupError:
                return
            while True:
                self.check_cancelled()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise subprocess.TimeoutExpired(child.args, self.timeout)
                if queue.control(None, 1, min(0.1, remaining)):
                    return

    def run(self, *arguments, env=None):
        self.check_cancelled()
        with tempfile.TemporaryFile(dir=self.workspace) as output, tempfile.TemporaryFile(dir=self.workspace) as errors:
            child = subprocess.Popen(
                [str(argument) for argument in arguments], cwd=self.workspace, env=env,
                stdin=subprocess.DEVNULL, stdout=output, stderr=errors, start_new_session=True,
            )
            try:
                self.wait_for_leader(child)
                self.check_cancelled()
                if group_running(child.pid):
                    raise RuntimeError(f"{Path(arguments[0]).name} exited with background processes")
            finally:
                stop_and_reap(child)
            if child.returncode:
                errors.seek(max(0, errors.tell() - 4096))
                message = errors.read().decode(errors="replace").strip()
                raise RuntimeError(f"{Path(arguments[0]).name} exited with status {child.returncode}\n{message}")
            output.seek(0)
            return output.read(65536).decode().strip()


def run_attempt(check, parent, timeout):
    workspace = Path(tempfile.mkdtemp(prefix="shin-brew-upgrade-", dir=parent))
    runner = Runner(workspace, timeout)
    handlers = {number: signal.signal(number, runner.cancel) for number in (signal.SIGINT, signal.SIGTERM)}
    handlers[signal.SIGCHLD] = signal.signal(signal.SIGCHLD, signal.SIG_DFL)
    preserve = False
    try:
        check(runner)
        runner.check_cancelled()
    except CleanupPending as error:
        preserve = True
        raise CleanupPending(f"{error}. Preserved {workspace}") from error
    finally:
        try:
            if not preserve:
                shutil.rmtree(workspace)
        finally:
            for number, handler in handlers.items():
                signal.signal(number, handler)


def write_fixture(formula, directory, version):
    source = directory / f"shin-reserve-fixture-{version}"
    source.mkdir()
    executable = source / "shin-reserve-proof"
    executable.write_text(f"#!/bin/sh\nprintf '%s\\n' '{version}'\n")
    executable.chmod(0o755)
    archive = directory / f"{source.name}.tar.gz"
    with tarfile.open(archive, "w:gz") as packed:
        packed.add(source, arcname=source.name)
    checksum = hashlib.sha256(archive.read_bytes()).hexdigest()
    formula.write_text(f'''class ShinReserveFixture < Formula
  desc "Disposable package upgrade verification"
  homepage "https://example.invalid"
  url "{archive.as_uri()}"
  sha256 "{checksum}"
  license "Apache-2.0"

  def install
    bin.install "shin-reserve-proof"
  end
end
''')


def check_upgrade(runner, host_brew):
    directory = runner.workspace.resolve()
    repository = Path(runner.run(host_brew, "--repository"))
    api_cache = Path(runner.run(host_brew, "--cache")) / "api"
    prefix = directory / "homebrew"
    cellar = prefix / "Cellar"
    environment = {key: value for key, value in os.environ.items() if not key.startswith(("GIT_", "HOMEBREW_"))}
    environment.update(
        GIT_ALLOW_PROTOCOL="file",
        HOME=str(directory / "user"),
        XDG_CONFIG_HOME=str(directory / "config"),
        TMPDIR=str(directory / "temp"),
        HOMEBREW_CACHE=str(directory / "cache"),
        HOMEBREW_LOGS=str(directory / "logs"),
        HOMEBREW_TEMP=str(directory / "temp"),
        HOMEBREW_NO_AUTO_UPDATE="1",
        HOMEBREW_NO_ANALYTICS="1",
        HOMEBREW_NO_AUTOREMOVE="1",
        HOMEBREW_NO_INSTALLED_DEPENDENTS_CHECK="1",
        HOMEBREW_NO_ENV_HINTS="1",
    )
    for name in ("user", "config", "temp", "cache", "logs"):
        (directory / name).mkdir()
    if api_cache.is_dir():
        shutil.copytree(api_cache, directory / "cache/api")

    # The local clone supplies Homebrew itself, and package metadata comes from
    # the API. Git is restricted to local transports for every fixture command.
    runner.run("git", "clone", "--quiet", "--local", "--no-checkout", repository, prefix, env=environment)
    runner.run("git", "-C", prefix, "checkout", "--quiet", "--detach", "HEAD", env=environment)
    ruby = Path("Library/Homebrew/vendor/portable-ruby")
    if (repository / ruby).is_dir() and not (prefix / ruby).exists():
        shutil.copytree(repository / ruby, prefix / ruby, symlinks=True)

    def brew(*arguments):
        return runner.run(prefix / "bin/brew", *arguments, env=environment)

    if (Path(brew("--prefix")).resolve() != prefix or Path(brew("--cellar")).resolve() != cellar
            or Path(brew("--cache")).resolve() != directory / "cache"):
        raise RuntimeError("Homebrew did not select the disposable prefix, Cellar and cache")

    tap = prefix / "Library/Taps/shin-fixture/homebrew-reserve"
    formula = tap / "Formula/shin-reserve-fixture.rb"
    formula.parent.mkdir(parents=True)
    runner.run("git", "init", "--quiet", tap, env=environment)
    name = "shin-fixture/reserve/shin-reserve-fixture"
    write_fixture(formula, directory, "1.0.0")
    brew("trust", "--formula", name)
    brew("install", "--build-from-source", name)
    rack = cellar / "shin-reserve-fixture"
    if not (rack / "1.0.0").is_dir():
        raise RuntimeError("Homebrew did not install the first fixture version")

    write_fixture(formula, directory, "2.0.0")
    brew("upgrade", "--build-from-source", name)
    if {entry.name for entry in rack.iterdir()} != {"2.0.0"}:
        raise RuntimeError("Homebrew left an old fixture keg after upgrade")
    if runner.run(prefix / "bin/shin-reserve-proof", env=environment) != "2.0.0":
        raise RuntimeError("Homebrew did not link the new fixture keg")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=int, default=90, help="per-command timeout in seconds")
    options = parser.parse_args()
    if sys.platform != "darwin" or options.timeout <= 0:
        parser.error("This check needs macOS and a positive timeout")
    brew = shutil.which("brew")
    if not brew:
        parser.error("Homebrew must be available on PATH")
    # macOS Homebrew needs its own executable protected by the build sandbox.
    # A checkout inside the system temp directory would be writable there.
    parent = Path.home().resolve() / ".cache"
    parent.mkdir(mode=0o700, exist_ok=True)
    try:
        run_attempt(lambda runner: check_upgrade(runner, brew), parent, options.timeout)
    except Cancelled as error:
        print(f"Homebrew check cancelled by {signal.Signals(error.signum).name}", file=sys.stderr)
        return 128 + error.signum
    except subprocess.TimeoutExpired as error:
        print(error, file=sys.stderr)
        return 124
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        return 1
    print("Homebrew upgraded the fixture to 2.0.0 and removed its old keg.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
