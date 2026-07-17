from __future__ import annotations

import asyncio
import base64
import hashlib
import hmac
import io
import json
import os
import re
import tempfile
import threading
import wave
from contextlib import asynccontextmanager
from datetime import datetime, timezone
from email.utils import format_datetime
from pathlib import Path
from typing import Any
from urllib.parse import urlencode, urlsplit

from fastapi import FastAPI, Header, HTTPException, Request, Response, status


BASE_DIR = Path(__file__).resolve().parent
DATA_DIR = Path(os.getenv("DATA_DIR", str(BASE_DIR / "data"))).expanduser()
MODEL_NAME = os.getenv("FUNASR_MODEL", "iic/SenseVoiceSmall")
MODEL_DEVICE = os.getenv("FUNASR_DEVICE", "cpu")
DEVICE_TOKEN = os.getenv("DEVICE_TOKEN", "")
KEEP_AUDIO = os.getenv("KEEP_AUDIO", "false").lower() in {"1", "true", "yes"}
PRELOAD_MODEL = os.getenv("PRELOAD_MODEL", "true").lower() in {"1", "true", "yes"}
MAX_AUDIO_BYTES = int(os.getenv("MAX_AUDIO_BYTES", str(2 * 1024 * 1024)))
SPARK_APP_ID = os.getenv("SPARK_APP_ID", "")
SPARK_API_KEY = os.getenv("SPARK_API_KEY", "")
SPARK_API_SECRET = os.getenv("SPARK_API_SECRET", "")
SPARK_URL = os.getenv("SPARK_URL", "wss://spark-api.xf-yun.com/v4.0/chat")
SPARK_DOMAIN = os.getenv("SPARK_DOMAIN", "4.0Ultra")
SPARK_SYSTEM_PROMPT = os.getenv(
    "SPARK_SYSTEM_PROMPT",
    "你是运行在便携设备上的语音助手。请使用简洁、自然的中文回答，优先给出结论。",
)
SPARK_HISTORY_TURNS = max(1, int(os.getenv("SPARK_HISTORY_TURNS", "6")))
SPARK_CONTEXT_CHARS = max(1000, int(os.getenv("SPARK_CONTEXT_CHARS", "12000")))
SPARK_MAX_TOKENS = max(1, int(os.getenv("SPARK_MAX_TOKENS", "1024")))
SPARK_TEMPERATURE = float(os.getenv("SPARK_TEMPERATURE", "0.5"))
SPARK_TIMEOUT_SECONDS = float(os.getenv("SPARK_TIMEOUT_SECONDS", "60"))

EXPECTED_SAMPLE_RATE = 16000
EXPECTED_CHANNELS = 1
EXPECTED_SAMPLE_WIDTH = 2

class FunASRService:
    def __init__(self) -> None:
        self._model: Any | None = None
        self._load_lock = threading.Lock()
        self._inference_lock = threading.Lock()

    @property
    def loaded(self) -> bool:
        return self._model is not None

    def load(self) -> Any:
        if self._model is not None:
            return self._model

        with self._load_lock:
            if self._model is not None:
                return self._model

            try:
                from funasr import AutoModel
            except ImportError as exc:
                raise RuntimeError(
                    "FunASR is not installed. Run: python -m pip install -r requirements.txt"
                ) from exc

            print(f"Loading FunASR model {MODEL_NAME!r} on {MODEL_DEVICE!r}...")
            self._model = AutoModel(
                model=MODEL_NAME,
                vad_model="fsmn-vad",
                vad_kwargs={"max_single_segment_time": 30000},
                device=MODEL_DEVICE,
                disable_update=True,
            )
            print("FunASR model is ready")

        return self._model

    def transcribe(self, wav_path: str) -> str:
        model = self.load()
        with self._inference_lock:
            result = model.generate(
                input=wav_path,
                cache={},
                language="auto",
                use_itn=True,
                batch_size_s=60,
                merge_vad=True,
                merge_length_s=15,
            )

        if not result:
            return ""

        texts: list[str] = []
        for item in result if isinstance(result, list) else [result]:
            if isinstance(item, dict):
                text = item.get("text", "")
            else:
                text = str(item)
            if text:
                texts.append(str(text).strip())

        transcript = " ".join(texts).strip()
        try:
            from funasr.utils.postprocess_utils import rich_transcription_postprocess

            transcript = rich_transcription_postprocess(transcript)
        except (ImportError, AttributeError):
            # Older FunASR releases may not include the SenseVoice postprocessor.
            pass
        return transcript.strip()


class SparkChatService:
    @property
    def configured(self) -> bool:
        return bool(SPARK_APP_ID and SPARK_API_KEY and SPARK_API_SECRET)

    def signed_url(self, now: datetime | None = None) -> str:
        if not self.configured:
            raise RuntimeError(
                "Spark is not configured; set SPARK_APP_ID, SPARK_API_KEY and SPARK_API_SECRET"
            )

        parsed = urlsplit(SPARK_URL)
        if parsed.scheme != "wss" or not parsed.hostname or not parsed.path:
            raise RuntimeError("SPARK_URL must be a complete wss:// URL")

        current = now or datetime.now(timezone.utc)
        if current.tzinfo is None:
            current = current.replace(tzinfo=timezone.utc)
        date = format_datetime(current.astimezone(timezone.utc), usegmt=True)
        signature_source = (
            f"host: {parsed.hostname}\n"
            f"date: {date}\n"
            f"GET {parsed.path} HTTP/1.1"
        )
        digest = hmac.new(
            SPARK_API_SECRET.encode("utf-8"),
            signature_source.encode("utf-8"),
            digestmod=hashlib.sha256,
        ).digest()
        signature = base64.b64encode(digest).decode("ascii")
        authorization_source = (
            f'api_key="{SPARK_API_KEY}", algorithm="hmac-sha256", '
            f'headers="host date request-line", signature="{signature}"'
        )
        authorization = base64.b64encode(authorization_source.encode("utf-8")).decode("ascii")
        query = urlencode(
            {"authorization": authorization, "date": date, "host": parsed.hostname}
        )
        return f"{SPARK_URL}?{query}"

    def request_payload(self, messages: list[dict[str, str]], uid: str) -> dict[str, Any]:
        request_messages: list[dict[str, str]] = []
        if SPARK_SYSTEM_PROMPT:
            request_messages.append({"role": "system", "content": SPARK_SYSTEM_PROMPT})
        request_messages.extend(messages)
        return {
            "header": {"app_id": SPARK_APP_ID, "uid": uid[:32]},
            "parameter": {
                "chat": {
                    "domain": SPARK_DOMAIN,
                    "temperature": SPARK_TEMPERATURE,
                    "max_tokens": SPARK_MAX_TOKENS,
                }
            },
            "payload": {"message": {"text": request_messages}},
        }

    def chat(self, messages: list[dict[str, str]], uid: str) -> str:
        try:
            from websockets.sync.client import connect
        except ImportError as exc:
            raise RuntimeError("websockets is not installed") from exc

        chunks: list[str] = []
        payload = json.dumps(self.request_payload(messages, uid), ensure_ascii=False)
        try:
            with connect(
                self.signed_url(),
                open_timeout=SPARK_TIMEOUT_SECONDS,
                close_timeout=5,
            ) as websocket:
                websocket.send(payload)
                while True:
                    raw_message = websocket.recv(timeout=SPARK_TIMEOUT_SECONDS)
                    data = json.loads(raw_message)
                    header = data.get("header", {})
                    code = int(header.get("code", -1))
                    if code != 0:
                        message = header.get("message", "unknown error")
                        sid = header.get("sid", "unknown")
                        raise RuntimeError(f"Spark error {code}: {message} (sid={sid})")

                    choices = data.get("payload", {}).get("choices", {})
                    for item in choices.get("text", []):
                        content = item.get("content", "")
                        if content:
                            chunks.append(str(content))
                    if int(choices.get("status", header.get("status", 0))) == 2:
                        break
        except RuntimeError:
            raise
        except Exception as exc:
            raise RuntimeError(f"Spark request failed: {exc}") from exc

        answer = "".join(chunks).strip()
        if not answer:
            raise RuntimeError("Spark returned an empty answer")
        return answer


class ConversationStore:
    def __init__(self, chat_service: SparkChatService) -> None:
        self._chat_service = chat_service
        self._histories: dict[str, list[dict[str, str]]] = {}
        self._device_locks: dict[str, threading.Lock] = {}
        self._state_lock = threading.Lock()

    @property
    def session_count(self) -> int:
        with self._state_lock:
            return len(self._histories)

    def _device_lock(self, device_id: str) -> threading.Lock:
        with self._state_lock:
            return self._device_locks.setdefault(device_id, threading.Lock())

    @staticmethod
    def _uid(device_id: str) -> str:
        return hashlib.sha256(device_id.encode("utf-8")).hexdigest()[:32]

    def _trimmed(self, messages: list[dict[str, str]]) -> list[dict[str, str]]:
        trimmed = list(messages[-SPARK_HISTORY_TURNS * 2 :])
        while len(trimmed) > 2 and sum(len(item["content"]) for item in trimmed) > SPARK_CONTEXT_CHARS:
            del trimmed[:2]
        return trimmed

    def answer(self, device_id: str, user_text: str) -> str:
        with self._device_lock(device_id):
            with self._state_lock:
                history = list(self._histories.get(device_id, []))
            messages = self._trimmed(history)
            messages.append({"role": "user", "content": user_text})
            answer = self._chat_service.chat(messages, self._uid(device_id))
            messages.append({"role": "assistant", "content": answer})
            with self._state_lock:
                self._histories[device_id] = self._trimmed(messages)
            return answer

    def reset(self, device_id: str) -> None:
        with self._device_lock(device_id):
            with self._state_lock:
                self._histories.pop(device_id, None)


asr = FunASRService()
spark = SparkChatService()
conversations = ConversationStore(spark)
record_lock = threading.Lock()


@asynccontextmanager
async def lifespan(_: FastAPI):
    if PRELOAD_MODEL:
        await asyncio.to_thread(asr.load)
    yield


app = FastAPI(title="StickS3 Voice Chat Backend", version="1.1.0", lifespan=lifespan)


def validate_token(received: str | None) -> None:
    if DEVICE_TOKEN and not hmac.compare_digest(received or "", DEVICE_TOKEN):
        raise HTTPException(status_code=status.HTTP_401_UNAUTHORIZED, detail="invalid device token")


def inspect_wav(audio: bytes) -> float:
    try:
        with wave.open(io.BytesIO(audio), "rb") as wav_file:
            channels = wav_file.getnchannels()
            sample_width = wav_file.getsampwidth()
            sample_rate = wav_file.getframerate()
            frame_count = wav_file.getnframes()
            compression = wav_file.getcomptype()
    except (EOFError, wave.Error) as exc:
        raise HTTPException(status_code=400, detail=f"invalid WAV: {exc}") from exc

    if channels != EXPECTED_CHANNELS:
        raise HTTPException(status_code=400, detail="WAV must be mono")
    if sample_width != EXPECTED_SAMPLE_WIDTH:
        raise HTTPException(status_code=400, detail="WAV must use 16-bit samples")
    if sample_rate != EXPECTED_SAMPLE_RATE:
        raise HTTPException(status_code=400, detail="WAV sample rate must be 16000 Hz")
    if compression != "NONE":
        raise HTTPException(status_code=400, detail="WAV must contain uncompressed PCM")
    if frame_count == 0:
        raise HTTPException(status_code=400, detail="WAV contains no audio frames")
    return frame_count / sample_rate


def safe_device_id(value: str | None) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_.:-]", "_", value or "unknown")
    return cleaned[:64] or "unknown"


def persist_record(
    transcript: str,
    device_id: str,
    duration: float,
    audio: bytes,
    assistant_reply: str | None = None,
) -> str:
    now = datetime.now().astimezone()
    created_at = now.isoformat(timespec="seconds")
    record = {
        "created_at": created_at,
        "device_id": device_id,
        "duration_seconds": round(duration, 3),
        "model": MODEL_NAME,
        "text": transcript,
    }
    if assistant_reply is not None:
        record["llm_model"] = SPARK_DOMAIN
        record["reply"] = assistant_reply

    DATA_DIR.mkdir(parents=True, exist_ok=True)
    with record_lock:
        with (DATA_DIR / "transcripts.jsonl").open("a", encoding="utf-8") as file:
            file.write(json.dumps(record, ensure_ascii=False) + "\n")

        with (DATA_DIR / "transcripts.md").open("a", encoding="utf-8") as file:
            file.write(f"\n## {created_at}\n\n")
            file.write(f"- 设备：`{device_id}`\n")
            file.write(f"- 时长：{duration:.2f} 秒\n")
            file.write(f"- 模型：`{MODEL_NAME}`\n\n")
            file.write("**用户：** " + (transcript or "（没有识别到文字）") + "\n")
            if assistant_reply is not None:
                file.write("\n**助手：** " + assistant_reply + "\n")

        if KEEP_AUDIO:
            audio_dir = DATA_DIR / "audio"
            audio_dir.mkdir(exist_ok=True)
            timestamp = now.strftime("%Y%m%d-%H%M%S-%f")
            audio_path = audio_dir / f"{timestamp}-{device_id}.wav"
            audio_path.write_bytes(audio)

    return created_at


@app.get("/health")
def health() -> dict[str, Any]:
    return {
        "status": "ok",
        "model": MODEL_NAME,
        "device": MODEL_DEVICE,
        "model_loaded": asr.loaded,
        "spark_domain": SPARK_DOMAIN,
        "spark_configured": spark.configured,
        "conversation_sessions": conversations.session_count,
    }


async def read_audio(request: Request) -> tuple[bytes, float]:
    content_type = request.headers.get("content-type", "").split(";", 1)[0].strip().lower()
    if content_type not in {"audio/wav", "audio/x-wav", "application/octet-stream"}:
        raise HTTPException(status_code=415, detail="Content-Type must be audio/wav")

    content_length = request.headers.get("content-length")
    try:
        if content_length and int(content_length) > MAX_AUDIO_BYTES:
            raise HTTPException(status_code=413, detail="audio payload is too large")
    except ValueError as exc:
        raise HTTPException(status_code=400, detail="invalid Content-Length") from exc

    audio = await request.body()
    if len(audio) > MAX_AUDIO_BYTES:
        raise HTTPException(status_code=413, detail="audio payload is too large")
    return audio, inspect_wav(audio)


async def recognize(audio: bytes) -> str:
    temp_path: str | None = None
    try:
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as temp_file:
            temp_file.write(audio)
            temp_path = temp_file.name
        return await asyncio.to_thread(asr.transcribe, temp_path)
    except RuntimeError as exc:
        raise HTTPException(status_code=503, detail=str(exc)) from exc
    except Exception as exc:
        raise HTTPException(status_code=500, detail=f"transcription failed: {exc}") from exc
    finally:
        if temp_path:
            Path(temp_path).unlink(missing_ok=True)


@app.post("/transcribe", response_class=Response)
async def transcribe(
    request: Request,
    x_device_id: str | None = Header(default=None),
    x_device_token: str | None = Header(default=None),
) -> Response:
    validate_token(x_device_token)

    audio, duration = await read_audio(request)
    device_id = safe_device_id(x_device_id)
    transcript = await recognize(audio)
    persist_record(transcript, device_id, duration, audio)
    return Response(content=transcript, media_type="text/plain; charset=utf-8")


@app.post("/chat", response_class=Response)
async def voice_chat(
    request: Request,
    x_device_id: str | None = Header(default=None),
    x_device_token: str | None = Header(default=None),
) -> Response:
    validate_token(x_device_token)
    audio, duration = await read_audio(request)
    device_id = safe_device_id(x_device_id)
    transcript = await recognize(audio)

    if not transcript:
        reply = "没有听清，请再说一次。"
    else:
        try:
            reply = await asyncio.to_thread(conversations.answer, device_id, transcript)
        except RuntimeError as exc:
            persist_record(transcript, device_id, duration, audio)
            raise HTTPException(status_code=502, detail=str(exc)) from exc
        except Exception as exc:
            persist_record(transcript, device_id, duration, audio)
            raise HTTPException(status_code=502, detail=f"chat failed: {exc}") from exc

    persist_record(transcript, device_id, duration, audio, reply)
    return Response(content=reply, media_type="text/plain; charset=utf-8")


@app.post("/conversation/reset")
def reset_conversation(
    x_device_id: str | None = Header(default=None),
    x_device_token: str | None = Header(default=None),
) -> dict[str, str]:
    validate_token(x_device_token)
    device_id = safe_device_id(x_device_id)
    conversations.reset(device_id)
    return {"status": "reset", "device_id": device_id}
