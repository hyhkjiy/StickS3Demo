import io
import json
import tempfile
import unittest
import wave
from datetime import datetime, timezone
from pathlib import Path
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit

import app
from fastapi.testclient import TestClient


def make_wav(seconds: float = 0.5) -> bytes:
    output = io.BytesIO()
    with wave.open(output, "wb") as wav_file:
        wav_file.setnchannels(1)
        wav_file.setsampwidth(2)
        wav_file.setframerate(16000)
        wav_file.writeframes(b"\0\0" * int(16000 * seconds))
    return output.getvalue()


class AudioValidationTests(unittest.TestCase):
    def test_accepts_expected_pcm_format(self) -> None:
        self.assertAlmostEqual(app.inspect_wav(make_wav()), 0.5, places=2)

    def test_rejects_empty_audio(self) -> None:
        empty = io.BytesIO()
        with wave.open(empty, "wb") as wav_file:
            wav_file.setnchannels(1)
            wav_file.setsampwidth(2)
            wav_file.setframerate(16000)
            wav_file.writeframes(b"")
        with self.assertRaises(Exception):
            app.inspect_wav(empty.getvalue())

    def test_persists_jsonl_and_markdown(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir, patch.object(app, "DATA_DIR", Path(temp_dir)):
            app.persist_record("测试记录", "device-1", 0.5, make_wav(), "测试回答")
            rows = (Path(temp_dir) / "transcripts.jsonl").read_text(encoding="utf-8").splitlines()
            self.assertEqual(json.loads(rows[0])["text"], "测试记录")
            self.assertEqual(json.loads(rows[0])["reply"], "测试回答")
            markdown = (Path(temp_dir) / "transcripts.md").read_text(encoding="utf-8")
            self.assertIn("测试记录", markdown)
            self.assertIn("测试回答", markdown)


class SparkChatTests(unittest.TestCase):
    def test_signed_url_contains_expected_authentication_fields(self) -> None:
        service = app.SparkChatService()
        with patch.multiple(
            app,
            SPARK_APP_ID="app-id",
            SPARK_API_KEY="api-key",
            SPARK_API_SECRET="api-secret",
            SPARK_URL="wss://spark-api.xf-yun.com/v4.0/chat",
        ):
            url = service.signed_url(datetime(2026, 7, 16, 8, 0, tzinfo=timezone.utc))

        parsed = urlsplit(url)
        query = parse_qs(parsed.query)
        self.assertEqual(parsed.scheme, "wss")
        self.assertEqual(parsed.path, "/v4.0/chat")
        self.assertEqual(query["host"], ["spark-api.xf-yun.com"])
        self.assertIn("authorization", query)
        self.assertIn("date", query)

    def test_payload_includes_system_prompt_and_conversation(self) -> None:
        service = app.SparkChatService()
        messages = [{"role": "user", "content": "你好"}]
        with patch.multiple(app, SPARK_APP_ID="app-id", SPARK_SYSTEM_PROMPT="简洁回答"):
            payload = service.request_payload(messages, "device-user")

        sent = payload["payload"]["message"]["text"]
        self.assertEqual(sent[0], {"role": "system", "content": "简洁回答"})
        self.assertEqual(sent[1], messages[0])
        self.assertEqual(payload["header"]["app_id"], "app-id")


class FakeChatService:
    def __init__(self) -> None:
        self.calls: list[tuple[list[dict[str, str]], str]] = []

    def chat(self, messages: list[dict[str, str]], uid: str) -> str:
        self.calls.append((list(messages), uid))
        return f"回答{len(self.calls)}"


class ConversationStoreTests(unittest.TestCase):
    def test_keeps_context_per_device_and_can_reset(self) -> None:
        fake = FakeChatService()
        store = app.ConversationStore(fake)  # type: ignore[arg-type]

        self.assertEqual(store.answer("device-1", "第一问"), "回答1")
        self.assertEqual(store.answer("device-1", "第二问"), "回答2")
        self.assertEqual(
            fake.calls[1][0],
            [
                {"role": "user", "content": "第一问"},
                {"role": "assistant", "content": "回答1"},
                {"role": "user", "content": "第二问"},
            ],
        )

        store.answer("device-2", "独立问题")
        self.assertEqual(fake.calls[2][0], [{"role": "user", "content": "独立问题"}])

        store.reset("device-1")
        store.answer("device-1", "重新开始")
        self.assertEqual(fake.calls[3][0], [{"role": "user", "content": "重新开始"}])


class ApiTests(unittest.TestCase):
    def test_voice_chat_returns_assistant_reply(self) -> None:
        with (
            tempfile.TemporaryDirectory() as temp_dir,
            patch.object(app, "DATA_DIR", Path(temp_dir)),
            patch.object(app.asr, "transcribe", return_value="今天天气如何"),
            patch.object(app.conversations, "answer", return_value="今天适合出门。") as answer,
        ):
            response = TestClient(app.app).post(
                "/chat",
                content=make_wav(),
                headers={"Content-Type": "audio/wav", "X-Device-Id": "device-1"},
            )

            self.assertEqual(response.status_code, 200)
            self.assertEqual(response.text, "今天适合出门。")
            answer.assert_called_once_with("device-1", "今天天气如何")
            record = json.loads(
                (Path(temp_dir) / "transcripts.jsonl").read_text(encoding="utf-8").splitlines()[0]
            )
            self.assertEqual(record["reply"], "今天适合出门。")

    def test_reset_conversation_uses_device_id(self) -> None:
        with patch.object(app.conversations, "reset") as reset:
            response = TestClient(app.app).post(
                "/conversation/reset", headers={"X-Device-Id": "device-1"}
            )

        self.assertEqual(response.status_code, 200)
        reset.assert_called_once_with("device-1")


if __name__ == "__main__":
    unittest.main()
