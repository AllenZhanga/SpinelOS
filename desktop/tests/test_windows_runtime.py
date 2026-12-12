#!/usr/bin/env python3
"""Exercise runtime preparation without Steam, live downloads or user data."""
import concurrent.futures
import contextlib
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError

sys.dont_write_bytecode = True

HELPER = Path(__file__).resolve().parents[2] / "archiso/airootfs/usr/local/bin/spinel-windows"


def archive_bytes(name="release", extra=None, compression="gz"):
    output = io.BytesIO()
    with tarfile.open(fileobj=output, mode="w:" + compression) as archive:
        for filename, data in {
            name + "/proton": b"#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$WINEPREFIX/actual.args\"\n",
            name + "/toolmanifest.vdf": b'"require_tool_appid" "4183110"\n',
        }.items():
            member = tarfile.TarInfo(filename)
            member.size = len(data)
            member.mode = 0o755
            archive.addfile(member, io.BytesIO(data))
        if extra:
            archive.addfile(extra, io.BytesIO(b"x") if extra.isfile() else None)
    return output.getvalue()


class RuntimeTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="spinel-windows-test-")
        self.home = Path(self.temporary.name)
        self.bin = self.home / "bin"
        self.bin.mkdir()
        self.environment = patch.dict(os.environ, {
            "HOME": str(self.home), "XDG_DATA_HOME": str(self.home / "data"),
            "XDG_CONFIG_HOME": str(self.home / "config"), "PATH": str(self.bin) + ":/usr/bin:/bin",
        })
        self.environment.start()
        loader = importlib.machinery.SourceFileLoader("spinel_windows_test", str(HELPER))
        spec = importlib.util.spec_from_loader(loader.name, loader)
        self.module = importlib.util.module_from_spec(spec)
        loader.exec_module(self.module)
        self.target = self.home / "Downloads/安装包 & 游戏.exe"
        self.target.parent.mkdir()
        self.target.write_text("application")
        # A pre-existing Steam installation is neither a dependency nor a target.
        self.steam = self.home / ".local/share/Steam/config/config.vdf"
        self.steam.parent.mkdir(parents=True)
        self.steam.write_text('"CompatToolMapping" { "0" { "name" "user-choice" } }\n')
        self.steam_before = self.steam.read_bytes()
        umu = self.bin / "umu-run"
        umu.write_text("#!" + sys.executable + "\n" +
            "from pathlib import Path\nimport os,sys,json\n"
            "p=Path(os.environ['WINEPREFIX']);p.mkdir(parents=True,exist_ok=True)\n"
            "(p/'drive_c').mkdir(exist_ok=True)\n"
            "(p/'user.reg').touch(exist_ok=True)\n"
            "(p/'umu.json').write_text(json.dumps({'proton':os.environ['PROTONPATH'], 'update':os.environ['UMU_RUNTIME_UPDATE'], 'args':sys.argv[1:]}))\n"
            "sys.exit(7 if (p/'fail-prepare').exists() else 0)\n")
        umu.chmod(0o755)
        self.payloads = {}
        self.calls = []
        for engine, (_, repo) in self.module.ENGINES.items():
            payload = archive_bytes(engine)
            name = engine + "-1-x86_64.tar.gz"
            url = "https://github.com/" + repo + "/releases/download/test-1/" + name
            release = {"tag_name": "test-1", "assets": [{"name": name, "size": len(payload),
                "digest": "sha256:" + hashlib.sha256(payload).hexdigest(), "browser_download_url": url}]}
            self.payloads["https://api.github.com/repos/" + repo + "/releases/latest"] = json.dumps(release).encode()
            self.payloads[url] = payload
        def fetch(url):
            self.calls.append(url)
            return io.BytesIO(self.payloads[url])
        self.open_url = self.module.https_open
        self.network = patch.object(self.module, "https_open", side_effect=fetch)
        self.network.start()

    def tearDown(self):
        self.assertEqual(self.steam.read_bytes(), self.steam_before, "Steam settings changed")
        self.network.stop()
        self.environment.stop()
        self.temporary.cleanup()

    def test_default_and_status_do_not_install_or_touch_steam(self):
        profile = self.module.describe(self.module.profile_for(str(self.target)))
        self.assertEqual(profile["engine"], "umu")
        self.assertFalse(profile["ready"])
        self.assertFalse(self.calls)
        self.assertFalse(self.module.ROOT.exists())
        self.assertFalse(self.module.CONFIG.exists())

    def test_corrupt_profiles_are_isolated_but_owned_prefix_is_not_replaced(self):
        self.module.prepare(str(self.target), "umu")
        healthy = self.module.profile_for(str(self.target))
        broken_id = "2" * 64
        (self.module.CONFIG / (broken_id + ".json")).write_text('{broken')
        (self.module.CONFIG / 'notes.json').write_text('not a profile')
        warning = io.StringIO()
        with contextlib.redirect_stderr(warning):
            self.assertEqual(len(self.module.profiles()), 1)
            self.assertEqual(self.module.profile_for(str(self.target)), healthy)
            unrelated = self.module.profile_for(str(self.home / 'other.exe'))
            self.assertNotEqual(unrelated['id'], healthy['id'])
            inherited = Path(healthy['prefix']) / 'drive_c/program.exe'
            self.assertEqual(self.module.profile_for(str(inherited))['id'], healthy['id'])
        self.assertIn('已跳过损坏配置', warning.getvalue())
        with self.assertRaisesRegex(RuntimeError, '保留原环境'):
            self.module.profile_for(str(self.module.ROOT / 'apps' / broken_id / 'drive_c/program.exe'))
        (self.module.CONFIG / (healthy['id'] + '.json')).write_text('{broken')
        with self.assertRaisesRegex(RuntimeError, '无法读取应用配置'):
            self.module.profile_for(str(self.target))
        (self.module.CONFIG / (broken_id + '.json')).unlink()
        with self.assertRaisesRegex(RuntimeError, '配置缺失'):
            self.module.profile_for(str(self.module.ROOT / 'apps' / broken_id / 'drive_c/program.exe'))

    def test_catalog_skips_one_broken_runtime_marker(self):
        self.module.prepare(str(self.target), 'umu')
        healthy = self.module.profile_for(str(self.target))
        other = self.home / 'other.exe'; other.touch()
        self.module.prepare(str(other), 'umu')
        bad = self.module.profile_for(str(other))
        (Path(bad['prefix']) / '.spinel-runtime-ready.json').write_text('{broken')
        output, errors = io.StringIO(), io.StringIO()
        with patch.object(sys, 'argv', ['spinel-windows', 'list']), contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            self.module.main()
        self.assertIn('[' + healthy['id'] + ']', output.getvalue())
        self.assertNotIn('[' + bad['id'] + ']', output.getvalue())
        self.assertIn('已跳过损坏配置', errors.getvalue())

    def test_proxy_refresh_skips_broken_legacy_and_other_marker(self):
        self.module.prepare(str(self.target), 'umu')
        healthy = self.module.profile_for(str(self.target))
        other = self.home / 'other.exe'; other.touch()
        self.module.prepare(str(other), 'umu')
        broken = self.module.profile_for(str(other))
        (Path(broken['prefix']) / '.spinel-runtime-ready.json').write_text('{broken')
        self.module.LEGACY.mkdir()
        (self.module.CONFIG / 'legacy.json').write_text('{broken')
        with patch.object(sys, 'argv', ['spinel-windows', 'sync-proxy']), contextlib.redirect_stderr(io.StringIO()), patch.object(self.module, 'run_profile') as launch:
            self.module.main()
        self.assertEqual(launch.call_count, 1)
        self.assertEqual(launch.call_args.args[0]['id'], healthy['id'])

    def test_alternate_compression_requires_the_same_build_and_integrity(self):
        release = json.loads(next(value for key, value in self.payloads.items() if key.startswith('https://api.github.com')))
        original = release['assets'][0]
        alternate = dict(original, name=original['name'].replace('.tar.gz', '.tar.xz'))
        alternate['browser_download_url'] = original['browser_download_url'].replace('.tar.gz', '.tar.xz')
        release['assets'].append(alternate)
        self.assertEqual(self.module.release_asset('umu', release)[1]['name'], alternate['name'])
        alternate.pop('digest')
        self.assertEqual(self.module.release_asset('umu', release)[1]['name'], original['name'])
        release['assets'].append(dict(original, name='another-build.tar.gz'))
        with self.assertRaisesRegex(RuntimeError, '唯一确定'):
            self.module.release_asset('umu', release)

    def test_upstream_failures_have_actionable_errors(self):
        # Bypass only the suite's network stub; no real requests are made.
        open_url = self.open_url
        for status, headers, message in [(403, {'X-RateLimit-Remaining': '0'}, '额度'),
                                         (429, {}, '额度'), (503, {}, '暂时不可用'), (404, {}, 'HTTP 404')]:
            error = HTTPError('https://api.github.com/test', status, 'failure', headers, None)
            with patch.object(self.module, 'urlopen', side_effect=error), self.assertRaisesRegex(RuntimeError, message):
                open_url('https://api.github.com/test')
        with patch.object(self.module, 'urlopen', side_effect=URLError('offline')), self.assertRaisesRegex(RuntimeError, '网络和代理'):
            open_url('https://api.github.com/test')

    def test_we_release_installs_binary_with_sidecar_and_preserves_application_data(self):
        self.module.prepare(str(self.target), "dw")
        original = self.module.profile_for(str(self.target))
        prefix = Path(original["prefix"])
        game = prefix / "drive_c/Games/installed.exe"
        game.parent.mkdir(parents=True)
        game.write_bytes(b"existing installed game and saves")
        inode = game.stat().st_ino
        (prefix / "user.reg").write_text("existing application settings")
        other = self.home / "other.exe"
        other.touch()
        self.module.prepare(str(other), "dw")
        unrelated = self.module.profile_for(str(other))
        unrelated_config = self.module.CONFIG / (unrelated["id"] + ".json")
        unrelated_before = unrelated_config.read_bytes()

        # Match WE's release layout, including its separate patched-source tarball.
        tag = "we-proton-ge11-14-33"
        repo = self.module.ENGINES["we"][1]
        base = "https://github.com/" + repo + "/releases/download/" + tag + "/"
        name = tag + ".tar.xz"
        binary = archive_bytes(tag, compression="xz")
        source = {"name": tag + "-source.tar.xz", "size": 100,
                  "digest": "sha256:" + "a" * 64, "browser_download_url": base + tag + "-source.tar.xz"}
        checksum_name = tag + ".sha512sum"
        release = {"tag_name": tag, "assets": [source,
            {"name": checksum_name, "browser_download_url": base + checksum_name},
            {"name": name, "size": len(binary), "browser_download_url": base + name}]}
        self.payloads["https://api.github.com/repos/" + repo + "/releases/latest"] = json.dumps(release).encode()
        self.payloads[base + name] = binary
        self.payloads[base + checksum_name] = (hashlib.sha512(binary).hexdigest() + "  " + name + "\n").encode()

        self.module.prepare(str(game), "we")
        selected = self.module.describe(self.module.profile_for(str(self.target)))
        self.assertEqual((selected["id"], selected["prefix"]), (original["id"], original["prefix"]))
        self.assertEqual((selected["engine"], selected["version"], selected["ready"]), ("we", tag, True))
        runner = self.module.ROOT / "runners/we" / tag
        self.assertEqual(json.loads((prefix / "umu.json").read_text())["proton"], str(runner))
        self.assertEqual(json.loads((runner / ".spinel-install.json").read_text())["algorithm"], "sha512")
        self.assertNotIn(source["browser_download_url"], self.calls)
        self.assertEqual((game.stat().st_ino, game.read_bytes()), (inode, b"existing installed game and saves"))
        self.assertEqual((prefix / "user.reg").read_text(), "existing application settings")
        self.assertEqual((prefix / ".spinel-before-umu/user.reg").read_text(), "existing application settings")
        self.assertEqual(unrelated_config.read_bytes(), unrelated_before)
        self.assertTrue(self.module.describe(unrelated)["ready"])
        self.assertFalse((self.module.ROOT / "runners/umu").exists())

    def test_source_only_release_is_not_a_runnable_engine(self):
        for suffix in ["-source", "_sources", ".src"]:
            with self.subTest(suffix=suffix):
                release = {"tag_name": "test-1", "assets": [{"name": "test-1" + suffix + ".tar.xz"}]}
                with self.assertRaisesRegex(RuntimeError, "唯一确定"):
                    self.module.release_asset("we", release)

    def test_prepare_without_steam_and_share_engine(self):
        self.module.prepare(str(self.target), "umu")
        first = self.module.describe(self.module.profile_for(str(self.target)))
        self.assertTrue(first["ready"])
        setup = json.loads((Path(first["prefix"]) / "umu.json").read_text())
        self.assertEqual(setup["update"], "0")
        self.assertEqual(setup["args"], [r"C:\windows\system32\cmd.exe", "/c", "exit", "0"])
        self.assertEqual(setup["proton"], str(Path(first["proton"]).parent))
        other = self.home / "other.exe"
        other.touch()
        self.module.prepare(str(other), "umu")
        second = self.module.describe(self.module.profile_for(str(other)))
        self.assertNotEqual(first["prefix"], second["prefix"])
        self.assertEqual(first["proton"], second["proton"])
        self.assertEqual(len(self.calls), 2, "each app downloaded another engine")

    def test_optional_engines_and_installed_shortcuts_inherit_profile(self):
        self.module.prepare(str(self.target), "ge")
        value = self.module.profile_for(str(self.target))
        prefix = Path(value["prefix"])
        link = prefix / "drive_c/ProgramData/Start Menu/installed.lnk"
        link.parent.mkdir(parents=True)
        link.touch()
        self.assertEqual(self.module.profile_for(str(link))["id"], value["id"])
        self.assertEqual(self.module.profile_for(str(link))["engine"], "ge")
        (prefix / "user.reg").write_text("existing settings and saves")
        self.module.prepare(str(link), "dw")
        switched = self.module.describe(self.module.profile_for(str(self.target)))
        self.assertEqual(switched["engine"], "dw")
        self.assertTrue(switched["ready"])
        self.assertEqual((prefix / ".spinel-before-umu/user.reg").read_text(), "existing settings and saves")
        self.assertFalse((self.module.ROOT / "runners/umu").exists(), "optional selection also downloaded default")

    def test_failure_preserves_selection_but_requires_repreparation(self):
        self.module.prepare(str(self.target), "umu")
        before = self.module.profile_for(str(self.target))
        prefix = Path(before["prefix"])
        (prefix / "fail-prepare").touch()
        with self.assertRaisesRegex(RuntimeError, "准备失败"):
            self.module.prepare(str(self.target), "ge")
        after = self.module.profile_for(str(self.target))
        self.assertEqual(before, after)
        self.assertFalse(self.module.describe(after)["ready"])

    def test_running_application_blocks_switch_before_install(self):
        with patch.object(self.module, "active_servers", return_value=True):
            with self.assertRaisesRegex(RuntimeError, "运行"):
                self.module.prepare(str(self.target), "dw")
        self.assertEqual(self.calls, [])

    def test_corrupt_download_never_publishes_runner(self):
        url = next(key for key in self.payloads if key.startswith("https://github.com/"))
        self.payloads[url] = self.payloads[url][:-1] + b"X"
        with self.assertRaisesRegex(RuntimeError, "校验失败"):
            self.module.install_engine("umu")
        self.assertFalse((self.module.ROOT / "runners/umu/current.json").exists())
        self.assertEqual(list((self.module.ROOT / "runners/umu").glob(".install-*")), [])

    def test_sidecar_checksum_and_wrong_architecture(self):
        repo = self.module.ENGINES["ge"][1]
        key = "https://api.github.com/repos/" + repo + "/releases/latest"
        release = json.loads(self.payloads[key])
        asset = release["assets"][0]
        asset.pop("digest")
        checksum_url = asset["browser_download_url"] + ".sha512sum"
        release["assets"].append({"name": asset["name"] + ".sha512sum", "browser_download_url": checksum_url})
        self.payloads[checksum_url] = (hashlib.sha512(self.payloads[asset["browser_download_url"]]).hexdigest() + "  " + asset["name"]).encode()
        self.payloads[key] = json.dumps(release).encode()
        self.assertTrue(self.module.install_engine("ge")[0].is_dir())
        asset["name"] = "engine-aarch64.tar.gz"
        with self.assertRaisesRegex(RuntimeError, "x86_64"):
            self.module.release_asset("ge", release)

    def test_archive_escape_links_and_special_files_are_rejected(self):
        for kind in ["parent", "absolute", "symlink", "device"]:
            member = tarfile.TarInfo("../../escaped" if kind == "parent" else "/escaped" if kind == "absolute" else "release/escape")
            if kind == "symlink":
                member.type = tarfile.SYMTYPE
                member.linkname = "../../escaped"
            elif kind == "device":
                member.type = tarfile.CHRTYPE
            else:
                member.size = 1
            archive = self.home / (kind + ".tar.gz")
            archive.write_bytes(archive_bytes(extra=member))
            destination = self.home / kind
            destination.mkdir()
            with self.subTest(kind=kind), self.assertRaises((RuntimeError, tarfile.TarError)):
                self.module.extract_runner(archive, destination)
        self.assertFalse((self.home / "escaped").exists())

    def test_concurrent_install_is_shared(self):
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            values = list(pool.map(lambda _: self.module.install_engine("umu"), range(2)))
        self.assertEqual(values[0], values[1])
        self.assertEqual(len(self.calls), 2)

    def test_existing_application_keeps_pinned_version(self):
        self.module.prepare(str(self.target), "umu")
        self.module.atomic_json(self.module.ROOT / "runners/umu/current.json", {"version": "future-version"})
        value = self.module.describe(self.module.profile_for(str(self.target)))
        self.assertEqual(value["version"], "test-1")
        self.assertTrue(value["ready"])
        self.module.prepare(str(self.target), "umu")
        self.assertEqual(self.module.profile_for(str(self.target))["version"], "test-1")

    def test_profile_path_escape_is_rejected(self):
        value = self.module.profile_for(str(self.target))
        value["prefix"] = str(self.home / "unmanaged")
        with self.assertRaisesRegex(RuntimeError, "不属于"):
            self.module.save_profile(value)
        value["prefix"] = str(self.module.LEGACY)
        value["version"] = "../../other"
        with self.assertRaisesRegex(RuntimeError, "版本"):
            self.module.save_profile(value)

    def test_legacy_game_data_stays_in_place(self):
        self.module.LEGACY.mkdir(parents=True)
        (self.module.LEGACY / "user.reg").write_text("legacy registry")
        game = self.module.LEGACY / "drive_c/Program Files/game.exe"
        game.parent.mkdir(parents=True)
        game.write_bytes(b"do not copy or remove installed game")
        inode = game.stat().st_ino
        self.module.prepare(str(game), "umu")
        self.assertEqual(self.module.profile_for(str(game))["prefix"], str(self.module.LEGACY))
        self.assertEqual(game.stat().st_ino, inode)
        self.assertEqual((self.module.LEGACY / ".spinel-before-umu/user.reg").read_text(), "legacy registry")

    def test_cli_handles_unicode_spaces_and_ini_escaping(self):
        result = subprocess.run([sys.executable, str(HELPER), "status", "--target", str(self.target)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("engine=umu", result.stdout)
        self.assertIn(str(self.target), result.stdout)

    def test_shell_files_use_selected_proton_instead_of_host_wine(self):
        runner, _ = self.module.install_engine("dw")
        prefix = self.home / "private-prefix"
        prefix.mkdir()
        env = {"WINEPREFIX": str(prefix), "SPINEL_PROTON_EXEC": str(runner / "proton")}
        with patch.dict(os.environ, env), patch.object(self.module, "active_servers", return_value=False), \
                patch.object(self.module, "registry_settings"), patch.object(os, "execvpe") as execute:
            for extension in [".BAT", ".cmd", ".msi", ".LNK"]:
                target = self.target.with_name('启动 & "file"' + extension)
                target.touch()
                self.module.launch([str(target)])
                command, arguments, environment = execute.call_args.args
                self.assertEqual(command, "umu-run")
                self.assertEqual(arguments, ["umu-run", "start", "/wait", "/unix", str(target)])
                self.assertEqual(environment["WINEPREFIX"], str(prefix))
                self.assertEqual(environment["PROTONPATH"], str(runner))
                self.assertEqual(environment["PROTON_VERB"], "waitforexitandrun")
            self.module.launch([str(self.target)])
            self.assertEqual(execute.call_args.args[1], ["umu-run", str(self.target)])
        self.assertFalse((self.home / ".wine").exists())

    def test_registry_batch_preserves_ordering_and_both_winhttp_views(self):
        prefix = self.home / "registry-prefix"
        prefix.mkdir()
        env = {"SPINEL_WINE_PROXY_ENABLED": "1", "SPINEL_WINE_PROXY_SERVER": 'http=host"&example:80',
               "SPINEL_WINE_PROXY_BYPASS": "localhost", "SPINEL_WINE_PROXY_WININET": "01020304",
               "SPINEL_WINE_PROXY_WINHTTP": "05060708", "SPINEL_WINE_PROXY_BOOT": "test-boot",
               "SPINEL_WINE_PROXY_GENERATION": "2"}
        imports = []
        result_code = [0]
        def run(arguments, **kwargs):
            imports.append(Path(arguments[3]).read_text(encoding="utf-16"))
            return subprocess.CompletedProcess(arguments, result_code[0])
        with patch.dict(os.environ, env), patch.object(self.module.subprocess, "run", side_effect=run):
            self.module.registry_settings(prefix, self.home / "runner", True)
            self.assertEqual(len(imports), 1)
            self.assertIn("Wow6432Node", imports[0])
            self.assertEqual(imports[0].count('"WinHttpSettings"=hex:05,06,07,08'), 2)
            self.assertIn('host\\"&example', imports[0])
            self.module.registry_settings(prefix, self.home / "runner", True)
            self.assertEqual(len(imports), 1, "unchanged proxy restarted the runtime")
            os.environ.update({"SPINEL_WINE_PROXY_GENERATION": "1", "SPINEL_WINE_PROXY_ENABLED": "0"})
            self.module.registry_settings(prefix, self.home / "runner", True)
            self.assertEqual(len(imports), 1, "stale snapshot overwrote newer settings")
            os.environ["SPINEL_WINE_PROXY_GENERATION"] = "3"
            result_code[0] = 7
            before = (prefix / ".spinelos-proxy-state").read_text()
            with self.assertRaisesRegex(RuntimeError, "同步"):
                self.module.registry_settings(prefix, self.home / "runner", True)
            self.assertEqual((prefix / ".spinelos-proxy-state").read_text(), before)
            result_code[0] = 0
            self.module.registry_settings(prefix, self.home / "runner", True)
            self.assertIn('"ProxyEnable"=dword:00000000', imports[-1])
            self.assertEqual(list(prefix.glob(".registry-*.reg")), [])

    def test_local_upgrade_accepts_the_complete_windows_helper_payload(self):
        payload = self.home / "upgrade-payload"
        installed = self.home / "upgrade-root"
        installed.mkdir()
        names = ["spinel-ime", "spinel-ime-query", "spinel-ime-ctl", "spinel-ime-try", "spinel-ime-speech",
                 "spinel-ime-session", "spinel-ime-install", "start-spinel-desktop",
                 "spinel-wine", "spinel-proton", "spinel-windows", "spinel-dual-boot",
                 "spinel-windows-setup", "spinel-windows-stage", "spinel-windows-deploy"]
        for name in names:
            path = payload / "usr/local/bin" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#!/bin/sh\nexit 0\n")
            path.chmod(0o755)
        for name in ["LICENSE", "AUTHORS", "PROVENANCE.md", "pinyin_simp.dict.yaml"]:
            path = payload / "usr/local/share/spinel-ime/sources/pinyin-simp" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("attribution fixture\n")
        autostart = payload / "etc/xdg/labwc/autostart"
        autostart.parent.mkdir(parents=True)
        autostart.write_text("# isolated upgrade fixture\n")
        result = subprocess.run(["bash", str(HELPER.with_name("spinel-ime-install")),
                                 "--source", str(payload), "--root", str(installed)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in ["spinel-wine", "spinel-proton", "spinel-windows", "spinel-dual-boot",
                 "spinel-windows-setup", "spinel-windows-stage", "spinel-windows-deploy"]:
            path = installed / "usr/local/bin" / name
            self.assertEqual(path.read_bytes(), (payload / "usr/local/bin" / name).read_bytes())
            self.assertEqual(path.stat().st_mode & 0o777, 0o755)


if __name__ == "__main__":
    unittest.main()
