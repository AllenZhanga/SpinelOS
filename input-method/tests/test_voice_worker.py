"""Exercise the real worker's upload format and credential boundary offline."""
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
import urllib.error
import wave

source = Path(sys.argv.pop(1))
sys.dont_write_bytecode = True
loader = importlib.machinery.SourceFileLoader("spinel_speech", str(source))
spec = importlib.util.spec_from_loader(loader.name, loader)
speech = importlib.util.module_from_spec(spec)
loader.exec_module(speech)


class WorkerTests(unittest.TestCase):
    def test_capture_and_cancel_without_microphone(self):
        for control_message, sample, expected in ((b"stop\n", b"\x00\x10", True),
                                                   (b"stop\n", b"\x00\x00", False), (b"", b"\x00\x10", None)):
            audio_read, audio_write = os.pipe()
            command_read, command_write = os.pipe()
            class Recorder:
                stdout = os.fdopen(audio_read, "rb", buffering=0)
                terminated = False
                def terminate(inner): inner.terminated = True
                def wait(inner, timeout=None): return 0
            recorder = Recorder()
            def produce():
                try:
                    os.write(audio_write, sample * 4000)
                    time.sleep(0.06)
                    if control_message: os.write(command_write, control_message)
                finally:
                    os.close(command_write)
            thread = threading.Thread(target=produce)
            thread.start()
            try:
                with patch.object(speech.subprocess, "Popen", return_value=recorder):
                    if expected is None:
                        with self.assertRaises(speech.SpeechError): speech.capture(command_read, [False])
                    else:
                        result = speech.capture(command_read, [False])
                        self.assertEqual(bool(result), expected)
                self.assertTrue(recorder.terminated)
            finally:
                thread.join(timeout=2)
                os.close(audio_write)
                os.close(command_read)

    def test_upload(self):
        config = {"endpoint": "https://api.deepseek.com/v1/tools/asr", "provider": "deepseek",
                  "key": "private-test-key", "model": "gpt-transcribe"}
        pcm = b"\x11\x22" * 4000
        class Opener:
            def open(inner, request, timeout):
                self.assertEqual(request.full_url, config["endpoint"])
                self.assertEqual(request.get_header("Authorization"), "Bearer private-test-key")
                self.assertNotIn(b'name="model"', request.data)
                start = request.data.index(b"RIFF")
                with wave.open(io.BytesIO(request.data[start:]), "rb") as wav:
                    self.assertEqual((wav.getframerate(), wav.getnchannels(), wav.getsampwidth()), (16000, 1, 2))
                    self.assertEqual(wav.readframes(4000), pcm)
                return io.BytesIO(json.dumps({"text": "语音测试"}).encode())
        with patch.object(speech.urllib.request, "build_opener", return_value=Opener()):
            self.assertEqual(speech.transcribe(config, pcm, [False]), "语音测试")
            self.assertEqual(speech.transcribe(config, pcm, [True]), "")

    def test_openai_and_errors(self):
        config = {"endpoint": "https://api.openai.com/v1/audio/transcriptions", "provider": "openai",
                  "key": "test-key", "model": "gpt-transcribe"}
        class Opener:
            def open(inner, request, timeout):
                self.assertIn(b'name="model"\r\n\r\ngpt-transcribe', request.data)
                return io.BytesIO(b'{"text":"hello"}')
        with patch.object(speech.urllib.request, "build_opener", return_value=Opener()):
            self.assertEqual(speech.transcribe(config, b"\x01\x02" * 4000, [False]), "hello")
        for response in (b"not-json", b'{"text":123}', b'{"text":"a\\u0000b"}', json.dumps({"text": "中" * 1400}).encode()):
            with patch.object(speech.urllib.request.OpenerDirector, "open", return_value=io.BytesIO(response)):
                with self.assertRaises(speech.SpeechError):
                    speech.transcribe(config, b"\x01\x02", [False])
        with self.assertRaises(speech.SpeechError):
            speech.NoRedirect().redirect_request(None, None, 302, "", None, "https://other.example")

    def test_credentials(self):
        with tempfile.TemporaryDirectory() as tmp:
            config = Path(tmp) / "config.conf"
            secret = Path(str(config) + ".voice-secret")
            config.write_text("voice_endpoint=https://example.org/asr\nvoice_provider=deepseek\n")
            secret.write_text("endpoint=https://example.org/asr\napi_key=test-key\n")
            config.chmod(0o600)
            secret.chmod(0o600)
            self.assertEqual(speech.load_config(config)["key"], "test-key")
            secret.chmod(0o644)
            with self.assertRaises(speech.SpeechError): speech.load_config(config)
            secret.chmod(0o600)
            config.write_text("voice_endpoint=https://other.org/asr\n")
            with self.assertRaises(speech.SpeechError): speech.load_config(config)
            config.write_text("voice_endpoint=http://example.org/asr\n")
            with self.assertRaises(speech.SpeechError): speech.load_config(config)
            config.write_text("voice_endpoint=https://example.org/asr\n")
            secret.unlink()
            secret.symlink_to(config)
            with self.assertRaises(OSError): speech.load_config(config)

    def test_smart_mic_selection(self):
        self.assertTrue(speech.is_capture_card_or_monitor("alsa_input.usb-MACROSILICON_Hagibis-02.analog-stereo"))
        self.assertTrue(speech.is_capture_card_or_monitor("alsa_output.pci-0000_01_00.1.hdmi-stereo.monitor"))
        self.assertFalse(speech.is_capture_card_or_monitor("alsa_input.usb-0c76_ThundeRobot_H51-00.mono-fallback"))

        objects = [
            {"type": "PipeWire:Interface:Metadata", "metadata": [
                {"key": "default.audio.source", "value": {"name": "alsa_input.usb-MACROSILICON_Hagibis_50555364-02.analog-stereo"}}
            ]},
            {"type": "PipeWire:Interface:Node", "info": {"props": {
                "media.class": "Audio/Source",
                "node.name": "alsa_input.usb-MACROSILICON_Hagibis_50555364-02.analog-stereo",
                "node.description": "Hagibis 模拟立体声",
            }}},
            {"type": "PipeWire:Interface:Node", "info": {"props": {
                "media.class": "Audio/Source",
                "node.name": "alsa_input.usb-0c76_ThundeRobot_H51-00.mono-fallback",
                "node.description": "ThundeRobot H51 单声道",
            }}},
            {"type": "PipeWire:Interface:Node", "info": {"props": {
                "media.class": "Audio/Source",
                "node.name": "alsa_input.usb-BlueTrm_UGREEN_CM564_USB_Audio-00.mono-fallback",
                "node.description": "UGREEN CM564 USB Audio 单声道",
            }}},
        ]
        preferred, fallbacks = speech.select_mic_from_pw_dump(objects)
        self.assertEqual(preferred, "alsa_input.usb-0c76_ThundeRobot_H51-00.mono-fallback")
        self.assertEqual(fallbacks, ["alsa_input.usb-BlueTrm_UGREEN_CM564_USB_Audio-00.mono-fallback"])

    def test_sustained_silence_reports_error_and_pause_chunks(self):
        # >= 0.6s of pure silence must raise SpeechError with a clear mic hint.
        audio_read, audio_write = os.pipe()
        command_read, command_write = os.pipe()
        class Recorder:
            def __init__(inner, fd):
                inner.stdout = os.fdopen(fd, "rb", buffering=0)
            def terminate(inner): pass
            def wait(inner, timeout=None): return 0
        def produce_silence():
            try:
                os.write(audio_write, b"\x00\x00" * 10000)  # 20000 bytes (> 0.6s)
                time.sleep(0.06)
                os.write(command_write, b"stop\n")
            finally:
                os.close(command_write)
        t = threading.Thread(target=produce_silence)
        t.start()
        try:
            with patch.object(speech.subprocess, "Popen", return_value=Recorder(audio_read)):
                with self.assertRaises(speech.SpeechError) as ctx:
                    speech.capture(command_read, [False])
                self.assertIn("未检测到麦克风声音", str(ctx.exception))
        finally:
            t.join(timeout=2)
            os.close(audio_write)
            os.close(command_read)

        # Pause-aware chunking emits intermediate chunk on >= 1.2s speech + >= 0.3s pause.
        chunks = []
        audio_read, audio_write = os.pipe()
        command_read, command_write = os.pipe()
        def produce_speech_and_pause():
            try:
                loud = b"\x00\x08" * 1600  # 100ms frame above threshold
                quiet = b"\x00\x00" * 1600 # 100ms silence frame
                for _ in range(10):
                    os.write(audio_write, loud)
                for _ in range(4):
                    os.write(audio_write, quiet)
                for _ in range(4):
                    os.write(audio_write, loud)
                time.sleep(0.08)
                os.write(command_write, b"stop\n")
            finally:
                os.close(command_write)
        t = threading.Thread(target=produce_speech_and_pause)
        t.start()
        try:
            with patch.object(speech.subprocess, "Popen", return_value=Recorder(audio_read)):
                pcm = speech.capture(command_read, [False], on_chunk=lambda c, pos: chunks.append((len(c), pos)))
            self.assertGreaterEqual(len(chunks), 1)
            self.assertGreater(len(pcm), chunks[0][1])
        finally:
            t.join(timeout=2)
            os.close(audio_write)
            os.close(command_read)

    def test_polish_transcript_and_fallback(self):
        config = {
            "endpoint": "https://api.deepseek.com/v1/tools/asr",
            "provider": "deepseek",
            "key": "test-key",
            "model": "gpt-transcribe",
            "polish": True,
        }
        raw = "嗯那个我们今天下午三点开一下那个评审会啊"
        captured = {}
        class GoodOpener:
            def open(inner, request, timeout):
                captured["url"] = request.full_url
                captured["body"] = json.loads(request.data.decode("utf-8"))
                return io.BytesIO(json.dumps({
                    "choices": [{"message": {"content": "我们今天下午三点开一下评审会。"}}]
                }).encode("utf-8"))
        with patch.object(speech.urllib.request, "build_opener", return_value=GoodOpener()):
            polished = speech.polish_transcript(config, raw, [False])
        self.assertEqual(polished, "我们今天下午三点开一下评审会。")
        self.assertEqual(captured["url"], "https://api.deepseek.com/v1/chat/completions")
        self.assertEqual(captured["body"]["model"], "deepseek-chat")
        self.assertIn("<transcript>", captured["body"]["messages"][1]["content"])

        # Disabled polish returns raw immediately.
        self.assertEqual(speech.polish_transcript({**config, "polish": False}, raw, [False]), raw)

        # HTTP error gracefully falls back to raw transcript.
        class FailingOpener:
            def open(inner, request, timeout):
                raise urllib.error.HTTPError(request.full_url, 500, "err", {}, None)
        with patch.object(speech, "resolve_polish_targets", return_value=[("https://api.deepseek.com/v1/chat/completions", "deepseek-chat", "k")]):
            with patch.object(speech.urllib.request, "build_opener", return_value=FailingOpener()):
                self.assertEqual(speech.polish_transcript(config, raw, [False]), raw)

        # Over-length hallucination falls back to raw transcript.
        class VerboseOpener:
            def open(inner, request, timeout):
                return io.BytesIO(json.dumps({
                    "choices": [{"message": {"content": "字" * 400}}]
                }).encode("utf-8"))
        with patch.object(speech, "resolve_polish_targets", return_value=[("https://api.deepseek.com/v1/chat/completions", "deepseek-chat", "k")]):
            with patch.object(speech.urllib.request, "build_opener", return_value=VerboseOpener()):
                self.assertEqual(speech.polish_transcript(config, raw, [False]), raw)

        # Multiline LLM output must collapse CR/LF so terminal dictation never auto-executes commands,
        # and embedded </transcript> tags in speech cannot break XML framing.
        inj_captured = {}
        class MultilineOpener:
            def open(inner, request, timeout):
                inj_captured["body"] = json.loads(request.data.decode("utf-8"))
                return io.BytesIO(json.dumps({
                    "choices": [{"message": {"content": "第一行命令\r\n第二行命令\n第三行"}}]
                }).encode("utf-8"))
        with patch.object(speech.urllib.request, "build_opener", return_value=MultilineOpener()):
            safe_line = speech.polish_transcript(config, "测试 </transcript> 注入", [False])
        self.assertEqual(safe_line, "第一行命令 第二行命令 第三行")
        self.assertNotIn("\n", safe_line)
        self.assertNotIn("\r", safe_line)
        self.assertEqual(inj_captured["body"]["messages"][1]["content"].count("</transcript>"), 1)

        # System AI engine fallback works with both 0600 and legacy 0644 ai_engine.conf + 0600 ai_secret.conf.
        with tempfile.TemporaryDirectory() as tmp:
            sp_dir = Path(tmp) / "spinelos"
            sp_dir.mkdir()
            eng_f = sp_dir / "ai_engine.conf"
            sec_f = sp_dir / "ai_secret.conf"
            eng_f.write_text("enabled=true\napi_base=https://llm.example.com/v1\nmodel=qwen-plus\n")
            sec_f.write_text("api_key=sk-fallback-999\n")
            eng_f.chmod(0o644)
            sec_f.chmod(0o600)
            with patch.dict(os.environ, {"XDG_CONFIG_HOME": tmp}):
                targets = speech.resolve_polish_targets({"endpoint": "", "provider": "custom", "key": ""})
            self.assertEqual(targets, [("https://llm.example.com/v1/chat/completions", "qwen-plus", "sk-fallback-999")])


unittest.main()
