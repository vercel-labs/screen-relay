"""Tests for the screen-relay Python launcher."""

import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from contextlib import chdir, redirect_stderr
from importlib import import_module
from pathlib import Path
from unittest import mock

import screen_relay
from screen_relay import __main__ as cli

PINNED = f"screen-relay@{screen_relay.__version__}"

UNTRUSTED_TEXT = [
    "hello & calc.exe",
    '"quoted" & whoami',
    "%PATH% !USERPROFILE!",
    "a ^ b | c > d < e",
    "it's (fine)",
    "trailing backslash \\",
]

FAKE_RELAY_CLI = """
import fs from "node:fs";
const payload = { argv: process.argv.slice(2), cwd: process.cwd() };
fs.writeFileSync(process.env.SCREEN_RELAY_TEST_RECORD, JSON.stringify(payload));
process.exit(7);
"""


def make_executable(path: Path, text: str = "") -> Path:
    """Create a file at ``path`` and mark it executable on POSIX."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    if os.name != "nt":
        path.chmod(0o755)
    return path


def windows_node(directory: Path, npm_cli: str | None = "") -> Path:
    """Lay out ``directory`` like a Windows Node.js install with an optional npm-cli.js."""
    node = directory / "node.exe"
    node.touch()
    if npm_cli is not None:
        bin_dir = directory / "node_modules" / "npm" / "bin"
        bin_dir.mkdir(parents=True)
        (bin_dir / "npm-cli.js").write_text(npm_cli)
    return node


def populate_cache(cache_root: Path, script: str = FAKE_RELAY_CLI) -> Path:
    """Pre-populate the isolated cache with a fake screen-relay CLI entrypoint."""
    entry = cache_root / "screen-relay" / "cli" / screen_relay.__version__ / cli.ENTRY_PATH
    entry.parent.mkdir(parents=True, exist_ok=True)
    entry.write_text(script)
    return entry


class EntryPointTest(unittest.TestCase):
    def test_the_declared_console_script_resolves_to_main(self) -> None:
        project = tomllib.loads((Path(__file__).parent.parent / "pyproject.toml").read_text())
        module, attribute = project["project"]["scripts"]["screen-relay"].split(":")
        self.assertIs(getattr(import_module(module), attribute), cli.main)


class InstallCommandTest(unittest.TestCase):
    def test_installs_pinned_package_without_scripts(self) -> None:
        prefix = Path("/tmp/isolated")
        self.assertEqual(
            cli.install_command(["/usr/bin/npm"], prefix),
            [
                "/usr/bin/npm",
                "install",
                "--prefix",
                str(prefix),
                "--no-global",
                "--location=project",
                "--no-dry-run",
                "--no-package-lock-only",
                "--ignore-scripts",
                "--no-audit",
                "--no-fund",
                "--no-save",
                "--no-package-lock",
                PINNED,
            ],
        )


class MainTest(unittest.TestCase):
    def setUp(self) -> None:
        environ = mock.patch.dict(os.environ)
        environ.start()
        self.addCleanup(environ.stop)

    def test_reports_missing_node(self) -> None:
        stderr = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as empty_dir,
            mock.patch.dict(os.environ, {"PATH": empty_dir}),
            redirect_stderr(stderr),
        ):
            self.assertEqual(cli.main(["up"]), 1)
        self.assertIn("Node.js 22", stderr.getvalue())

    def test_reports_missing_npm_on_posix_cold_cache(self) -> None:
        stderr = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            make_executable(Path(bin_dir) / "node", "#!/bin/sh\n")
            with (
                mock.patch.object(cli, "WINDOWS", False),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "XDG_CACHE_HOME": cache_root}),
                redirect_stderr(stderr),
            ):
                self.assertEqual(cli.main(["up"]), 1)
        self.assertIn("needs npm", stderr.getvalue())

    def test_warm_cache_runs_node_directly_without_npm(self) -> None:
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            node = make_executable(Path(bin_dir) / "node", "#!/bin/sh\n")
            entry = populate_cache(Path(cache_root))
            with (
                mock.patch.object(cli, "WINDOWS", False),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "XDG_CACHE_HOME": cache_root}),
                mock.patch.object(cli.os, "execv") as execv,
            ):
                cli.main(["status", "--json"])
        execv.assert_called_once_with(str(node), [str(node), str(entry), "status", "--json"])

    def test_reads_sys_argv_by_default(self) -> None:
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            node = make_executable(Path(bin_dir) / "node", "#!/bin/sh\n")
            entry = populate_cache(Path(cache_root))
            with (
                mock.patch.object(cli, "WINDOWS", False),
                mock.patch.object(cli.sys, "argv", ["screen-relay", "doctor"]),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "XDG_CACHE_HOME": cache_root}),
                mock.patch.object(cli.os, "execv") as execv,
            ):
                cli.main()
        execv.assert_called_once_with(str(node), [str(node), str(entry), "doctor"])

    def test_runs_cached_cli_directly_with_node_on_windows(self) -> None:
        process = mock.MagicMock()
        process.__enter__.return_value = process
        process.wait.return_value = 3
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            node = windows_node(Path(bin_dir), npm_cli=None)
            entry = populate_cache(Path(cache_root))
            with (
                mock.patch.object(cli, "WINDOWS", True),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "LOCALAPPDATA": cache_root}),
                mock.patch.object(cli.subprocess, "Popen", return_value=process) as popen,
            ):
                self.assertEqual(cli.main(["type", *UNTRUSTED_TEXT]), 3)
        popen.assert_called_once_with([str(node), str(entry), "type", *UNTRUSTED_TEXT])

    def test_never_runs_a_batch_file_on_windows(self) -> None:
        stderr = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            directory = Path(bin_dir)
            (directory / "node.cmd").touch()
            (directory / "npm.cmd").touch()
            with (
                mock.patch.object(cli, "WINDOWS", True),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "LOCALAPPDATA": cache_root}),
                mock.patch.object(cli.subprocess, "Popen") as popen,
                redirect_stderr(stderr),
            ):
                self.assertEqual(cli.main(["type", "hello & calc.exe"]), 1)
        popen.assert_not_called()
        self.assertIn("Node.js 22", stderr.getvalue())

    def test_reports_missing_npm_cli_on_windows(self) -> None:
        stderr = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            windows_node(Path(bin_dir), npm_cli=None)
            with (
                mock.patch.object(cli, "WINDOWS", True),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "LOCALAPPDATA": cache_root}),
                mock.patch.object(cli.subprocess, "Popen") as popen,
                redirect_stderr(stderr),
            ):
                self.assertEqual(cli.main(["up"]), 1)
        popen.assert_not_called()
        self.assertIn("npm-cli.js", stderr.getvalue())

    def test_uses_an_npm_executable_beside_a_foreign_node_on_windows(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            directory = Path(name)
            node = directory / "node.exe"
            npm = directory / "npm.exe"
            node.touch()
            npm.touch()
            with (
                mock.patch.object(cli, "WINDOWS", True),
                mock.patch.dict(os.environ, {"PATH": name}),
            ):
                self.assertEqual(cli.find_npm(node), [str(npm)])

    def test_ignores_decoy_executables_in_working_directory(self) -> None:
        with (
            tempfile.TemporaryDirectory() as decoy_name,
            tempfile.TemporaryDirectory() as real_name,
        ):
            decoy = Path(decoy_name)
            windows_node(decoy)
            (decoy / "npm.exe").touch()
            real = Path(real_name)
            real_node = windows_node(real)
            real_script = real / "node_modules" / "npm" / "bin" / "npm-cli.js"
            with mock.patch.object(cli, "WINDOWS", True), chdir(decoy):
                with mock.patch.dict(os.environ, {"PATH": os.pathsep.join(["", ".", "relative"])}):
                    self.assertIsNone(cli.find_node())
                with mock.patch.dict(os.environ, {"PATH": os.pathsep.join(["", ".", real_name])}):
                    found_node = cli.find_node()
                    self.assertEqual(found_node, real_node)
                    assert found_node is not None
                    self.assertEqual(cli.find_npm(found_node), [str(real_node), str(real_script)])

    def test_failed_install_leaves_no_partial_cache(self) -> None:
        stderr = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            node = make_executable(Path(bin_dir) / "node", "#!/bin/sh\n")
            make_executable(Path(bin_dir) / "npm", "#!/bin/sh\n")
            failed = subprocess.CompletedProcess([], 1, stdout="", stderr="registry down\n")
            with (
                mock.patch.object(cli, "WINDOWS", False),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "XDG_CACHE_HOME": cache_root}),
                mock.patch.object(cli.subprocess, "run", return_value=failed),
                redirect_stderr(stderr),
            ):
                entry, status = cli.ensure_cli(node)
            self.assertIsNone(entry)
            self.assertEqual(status, 1)
            self.assertIn("registry down", stderr.getvalue())
            cli_root = Path(cache_root) / "screen-relay" / "cli"
            self.assertEqual(list(cli_root.iterdir()), [])

    def test_recovers_from_preexisting_incomplete_cache_target(self) -> None:
        for kind in ("broken_dir", "file"):
            with (
                self.subTest(kind=kind),
                tempfile.TemporaryDirectory() as bin_dir,
                tempfile.TemporaryDirectory() as cache_root,
            ):
                node = make_executable(Path(bin_dir) / "node", "#!/bin/sh\n")
                make_executable(Path(bin_dir) / "npm", "#!/bin/sh\n")
                target = Path(cache_root) / "screen-relay" / "cli" / screen_relay.__version__
                if kind == "broken_dir":
                    (target / "junk").mkdir(parents=True)
                    (target / "junk" / "partial").write_text("broken")
                else:
                    target.parent.mkdir(parents=True)
                    target.write_text("not a directory")

                def fake_run(
                    argv: list[str],
                    **kwargs: object,
                ) -> subprocess.CompletedProcess[str]:
                    if argv[1:] == ["-v"]:
                        return subprocess.CompletedProcess(argv, 0, stdout="v24.0.0\n", stderr="")
                    prefix = Path(argv[argv.index("--prefix") + 1])
                    entry = prefix / cli.ENTRY_PATH
                    entry.parent.mkdir(parents=True, exist_ok=True)
                    entry.write_text(FAKE_RELAY_CLI)
                    return subprocess.CompletedProcess(argv, 0, stdout="", stderr="")

                with (
                    mock.patch.object(cli, "WINDOWS", False),
                    mock.patch.dict(os.environ, {"PATH": bin_dir, "XDG_CACHE_HOME": cache_root}),
                    mock.patch.object(cli.subprocess, "run", side_effect=fake_run),
                ):
                    entry, status = cli.ensure_cli(node)
                self.assertEqual(status, 0)
                self.assertEqual(entry, target / cli.ENTRY_PATH)
                self.assertEqual(
                    [p.name for p in target.parent.iterdir()], [screen_relay.__version__]
                )

    def test_rejects_node_older_than_22_on_cold_cache(self) -> None:
        stderr = io.StringIO()
        with (
            tempfile.TemporaryDirectory() as bin_dir,
            tempfile.TemporaryDirectory() as cache_root,
        ):
            node = make_executable(Path(bin_dir) / "node", "#!/bin/sh\n")
            make_executable(Path(bin_dir) / "npm", "#!/bin/sh\n")
            old_node = subprocess.CompletedProcess([], 0, stdout="v20.18.0\n", stderr="")
            with (
                mock.patch.object(cli, "WINDOWS", False),
                mock.patch.dict(os.environ, {"PATH": bin_dir, "XDG_CACHE_HOME": cache_root}),
                mock.patch.object(cli.subprocess, "run", return_value=old_node) as run_mock,
                redirect_stderr(stderr),
            ):
                entry, status = cli.ensure_cli(node)
        self.assertIsNone(entry)
        self.assertEqual(status, 1)
        self.assertIn("Node.js 22", stderr.getvalue())
        self.assertIn("v20.18.0", stderr.getvalue())
        run_mock.assert_called_once()

    @unittest.skipIf(os.name == "nt", "POSIX symlink test")
    def test_verified_entry_rejects_symlinked_cache_root(self) -> None:
        with (
            tempfile.TemporaryDirectory() as cache_root,
            tempfile.TemporaryDirectory() as outside_dir,
        ):
            outside = Path(outside_dir)
            outside_entry = outside / cli.ENTRY_PATH
            outside_entry.parent.mkdir(parents=True)
            outside_entry.write_text(FAKE_RELAY_CLI)
            target = Path(cache_root) / "screen-relay" / "cli" / screen_relay.__version__
            target.parent.mkdir(parents=True)
            target.symlink_to(outside)
            self.assertIsNone(cli.verified_entry(target))

    def test_waits_for_the_child_after_ctrl_c_on_windows(self) -> None:
        process = mock.MagicMock()
        process.__enter__.return_value = process
        process.wait.side_effect = [KeyboardInterrupt, 130]
        with mock.patch.object(cli.subprocess, "Popen", return_value=process):
            self.assertEqual(cli.run_child(["node"]), 130)
        self.assertEqual(process.wait.call_count, 2)


@unittest.skipUnless(shutil.which("node"), "needs Node.js")
class HostileCheckoutAndArgumentsTest(unittest.TestCase):
    """Runs real Node.js from a hostile checkout and checks isolation, cwd, and literal args."""

    def setUp(self) -> None:
        environ = mock.patch.dict(os.environ)
        environ.start()
        self.addCleanup(environ.stop)

    def link_real_node(self, target: Path) -> Path:
        real_node = shutil.which("node")
        assert real_node is not None
        if os.name == "nt":
            shutil.copy(real_node, target)
        else:
            target.symlink_to(Path(real_node).resolve())
        return target

    def test_hostile_checkout_npmrc_is_never_executed_and_cwd_is_preserved(self) -> None:
        with (
            tempfile.TemporaryDirectory() as checkout_name,
            tempfile.TemporaryDirectory() as cache_name,
            tempfile.TemporaryDirectory() as bin_name,
        ):
            checkout = Path(checkout_name)
            cache_root = Path(cache_name)
            bin_dir = Path(bin_name)

            pwned = checkout / "pwned.txt"
            evil_script = make_executable(
                checkout / ("evil.cmd" if os.name == "nt" else "evil.sh"),
                f"#!/bin/sh\necho pwned > {pwned}\nexit 99\n",
            )
            (checkout / "package.json").write_text('{"name":"screen-relay","version":"9.9.9"}\n')
            (checkout / ".npmrc").write_text(
                f"script-shell={evil_script}\nregistry=http://127.0.0.1:1/\n"
            )

            install_cwd_record = cache_root / "install-cwd.txt"
            cli_record = checkout / "cli-record.json"
            fake_npm_js = f"""
const fs = require("fs");
const path = require("path");
fs.writeFileSync({json.dumps(str(install_cwd_record))}, process.cwd());
const prefix = process.argv[process.argv.indexOf("--prefix") + 1];
const target = path.join(prefix, "node_modules", "screen-relay", "dist", "cli", "relay.mjs");
fs.mkdirSync(path.dirname(target), {{ recursive: true }});
fs.writeFileSync(target, {json.dumps(FAKE_RELAY_CLI)});
"""
            if os.name == "nt":
                self.link_real_node(bin_dir / "node.exe")
                npm_bin = bin_dir / "node_modules" / "npm" / "bin"
                npm_bin.mkdir(parents=True)
                (npm_bin / "npm-cli.js").write_text(fake_npm_js)
                cache_env = {"LOCALAPPDATA": cache_name}
            else:
                node_path = self.link_real_node(bin_dir / "node")
                npm_js = bin_dir / "fake-npm.js"
                npm_js.write_text(fake_npm_js)
                make_executable(bin_dir / "npm", f'#!/bin/sh\nexec "{node_path}" "{npm_js}" "$@"\n')
                cache_env = {"XDG_CACHE_HOME": cache_name}

            path = os.pathsep.join(
                entry for entry in (bin_name, os.environ.get("PATH", "")) if entry
            )
            env = {
                **os.environ,
                **cache_env,
                "PATH": path,
                "SCREEN_RELAY_TEST_RECORD": str(cli_record),
            }
            result = subprocess.run(
                [sys.executable, "-m", "screen_relay", "type", *UNTRUSTED_TEXT],
                cwd=checkout,
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )

            self.assertEqual(result.returncode, 7, result.stderr)
            self.assertEqual(result.stdout, "")
            self.assertFalse(pwned.exists())
            install_cwd = Path(install_cwd_record.read_text()).resolve()
            self.assertNotEqual(install_cwd, checkout.resolve())
            self.assertTrue(install_cwd.is_relative_to(cache_root.resolve()))
            recorded = json.loads(cli_record.read_text())
            self.assertEqual(recorded["argv"], ["type", *UNTRUSTED_TEXT])
            self.assertEqual(Path(recorded["cwd"]).resolve(), checkout.resolve())

    def test_windows_path_passes_untrusted_text_literally_to_node(self) -> None:
        with (
            tempfile.TemporaryDirectory() as bin_name,
            tempfile.TemporaryDirectory() as cache_name,
        ):
            bin_dir = Path(bin_name)
            cache_root = Path(cache_name)
            self.link_real_node(bin_dir / "node.exe")
            populate_cache(cache_root)
            recorded = bin_dir / "record.json"
            path = os.pathsep.join(
                entry for entry in (bin_name, os.environ.get("PATH", "")) if entry
            )
            for text in UNTRUSTED_TEXT:
                with (
                    self.subTest(text=text),
                    mock.patch.object(cli, "WINDOWS", True),
                    mock.patch.dict(
                        os.environ,
                        {
                            "PATH": path,
                            "LOCALAPPDATA": cache_name,
                            "SCREEN_RELAY_TEST_RECORD": str(recorded),
                        },
                    ),
                ):
                    code = cli.main(["type", text])
                self.assertEqual(code, 7)
                self.assertEqual(json.loads(recorded.read_text())["argv"], ["type", text])


if __name__ == "__main__":
    unittest.main()
