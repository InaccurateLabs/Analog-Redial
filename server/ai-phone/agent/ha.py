"""Home Assistant house control: the caller's words go to Home Assistant's own conversation engine first. If it
understands ("turn off the kitchen light") it acts and its answer is spoken; if not, the persona's model answers.
Needs a long-lived access token (kept in a file on the server, never in this repository)."""
import json
import urllib.request


class HomeAssistant:
    def __init__(self, url, token, agent_id="conversation.home_assistant", timeout=8):
        self.url, self.token, self.agent_id, self.timeout = url.rstrip("/"), token, agent_id, timeout

    def command(self, text, language="en"):
        """The spoken answer if Home Assistant handled it, else None. Blocking."""
        body = json.dumps({"text": text, "language": language, "agent_id": self.agent_id}).encode()
        req = urllib.request.Request(self.url + "/api/conversation/process", body,
                                     {"Content-Type": "application/json", "Authorization": "Bearer " + self.token})
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                d = json.load(r)
        except Exception:
            return None
        resp = d.get("response", {})
        if resp.get("response_type") not in ("action_done", "query_answer"):
            return None
        speech = resp.get("speech", {}).get("plain", {}).get("speech", "").strip()
        return speech or None
