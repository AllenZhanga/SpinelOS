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


unittest.main()
