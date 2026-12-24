#!/bin/sh
# Models for the AI phone, tried in this order; a name that does not exist is skipped.
for m in qwen3:4b-instruct qwen3:8b llama3.2:3b gemma3:4b llama3.1:8b; do
  echo "== pulling $m"; docker exec ollama ollama pull "$m" 2>&1 | tail -2
done
echo "== done"; docker exec ollama ollama list
