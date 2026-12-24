# The AI phone agent: Kokoro for the voice (CPU), everything else over loopback HTTP. See ../README.md.
FROM python:3.12-slim
RUN pip install --no-cache-dir numpy kokoro-onnx
WORKDIR /app
COPY *.py /app/
COPY tools /app/tools
ENV PYTHONUNBUFFERED=1
CMD ["python", "agent.py"]
