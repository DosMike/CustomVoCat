FROM python:3.12-slim

ENV PYTHONUNBUFFERED=1 \
    PIP_NO_CACHE_DIR=1

RUN apt-get update && apt-get install -y --no-install-recommends \
        curl \
        ca-certificates \
        ffmpeg \
        libgomp1 \
    && rm -rf /var/lib/apt/lists/*

RUN pip install \
    fastapi \
    "uvicorn[standard]" \
    httpx \
    mcp \
    faster-whisper \
    piper-tts \
    numpy \
    pillow \
    yt-dlp

# Pre-download fast, natural German Piper TTS voice (de_DE-thorsten-medium, ~63 MB)
RUN mkdir -p /opt/voices && \
    curl -fsSL -o /opt/voices/de_DE-thorsten-medium.onnx \
      "https://huggingface.co/rhasspy/piper-voices/resolve/main/de/de_DE/thorsten/medium/de_DE-thorsten-medium.onnx" && \
    curl -fsSL -o /opt/voices/de_DE-thorsten-medium.onnx.json \
      "https://huggingface.co/rhasspy/piper-voices/resolve/main/de/de_DE/thorsten/medium/de_DE-thorsten-medium.onnx.json"

WORKDIR /app
COPY mcp_host.py /app/mcp_host.py
COPY yt_audio.py /app/yt_audio.py
COPY gemini_live_adapter.py /app/gemini_live_adapter.py
COPY server.py /app/server.py
COPY upnp_mcp_server.py /app/upnp_mcp_server.py
COPY mcp_servers.json /app/mcp_servers.json

EXPOSE 8765
CMD ["uvicorn", "server:app", "--host", "0.0.0.0", "--port", "8765", "--ws-ping-interval", "20", "--ws-ping-timeout", "20"]
