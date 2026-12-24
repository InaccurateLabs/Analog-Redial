#!/bin/sh
# Sets up the AI phone on this server: Ollama (the language model), speech to text, and the agent, each as a Docker
# container under ~/docker. Run it from a copy of the Analog Redial repo:
#
#   server/ai-phone/setup.sh                      # the default model, qwen3:8b (needs about 6 GB of GPU memory)
#   server/ai-phone/setup.sh qwen3:4b-instruct    # a smaller, faster model
#
# Safe to run again: it skips what is already there. It does not touch Asterisk (that needs root: see
# docs/ai-phone.md, step 3). Needs Docker with Compose; for the GPU, the NVIDIA container runtime.
set -e
MODEL=${1:-qwen3:8b}
HERE=$(cd "$(dirname "$0")" && pwd)
D=${AIPHONE_DIR:-$HOME/docker}
KOKORO=https://github.com/thewh1teagle/kokoro-onnx/releases/download/model-files-v1.0

command -v docker >/dev/null || { echo "Docker isn't installed (https://docs.docker.com/engine/install/)."; exit 1; }
docker compose version >/dev/null 2>&1 || { echo "Docker Compose (the 'docker compose' command) isn't installed."; exit 1; }
docker info >/dev/null 2>&1 || { echo "Can't talk to Docker: add yourself to the docker group, or run this with sudo -E."; exit 1; }
command -v curl >/dev/null || { echo "curl is needed."; exit 1; }

echo "== 1/4 Ollama"
mkdir -p "$D/ollama/models"
cp "$HERE"/ollama/docker-compose.yml "$HERE"/ollama/pull-models.sh "$D/ollama/"
(cd "$D/ollama" && docker compose up -d)
echo "   pulling $MODEL (a few GB the first time)"
until docker exec ollama ollama list >/dev/null 2>&1; do sleep 1; done
docker exec ollama ollama pull "$MODEL"

echo "== 2/4 speech to text"
mkdir -p "$D/ai-phone/stt/hf-cache"          # made by you, not Docker: Docker would make it root's
cp "$HERE"/stt/docker-compose.yml "$D/ai-phone/stt/"
(cd "$D/ai-phone/stt" && docker compose up -d)
for i in 1 2 3 4 5 6 7 8 9 10; do curl -sf http://127.0.0.1:8190/health >/dev/null && break; sleep 2; done
for m in base.en small.en; do
    curl -sf -X POST "http://127.0.0.1:8190/v1/models/Systran/faster-whisper-$m" >/dev/null || echo "   (couldn't preload $m; it downloads on first use)"
done

echo "== 3/4 the agent"
A="$D/ai-phone/agent"
mkdir -p "$A/models" "$A/secrets"
# copy the code and personas, but keep your edited agent.toml and personas if they exist
for f in "$HERE"/agent/*; do
    n=$(basename "$f")
    case "$n" in
        agent.toml|personas) [ -e "$A/$n" ] || cp -r "$f" "$A/" ;;
        tests|tools|__pycache__) ;;
        *) cp -r "$f" "$A/" ;;
    esac
done
for f in kokoro-v1.0.onnx voices-v1.0.bin; do
    [ -s "$A/models/$f" ] || { echo "   downloading $f"; curl -fL -o "$A/models/$f" "$KOKORO/$f"; }
done
# use the model you chose in the shipped personas (only if they still say the default)
if [ "$MODEL" != "qwen3:8b" ]; then sed -i.bak "s|^model = \"qwen3:8b\"|model = \"$MODEL\"|" "$A"/personas/*.toml && rm -f "$A"/personas/*.toml.bak; fi
(cd "$A" && docker compose up -d --build)

echo "== 4/4 check"
sleep 3
docker ps --format '   {{.Names}}: {{.Status}}' | grep -E 'ollama|speaches|ai-phone' || true
echo
echo "The agent is up. Next: Asterisk (needs root), then the dial codes on the board:"
echo "   sudo $HERE/asterisk/install.sh <your boards' subnet, e.g. 192.168.1.0/24>"
echo "Then see docs/ai-phone.md, steps 3 and 4."
