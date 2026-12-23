#!/usr/bin/env python3
"""A small MCP client for an Emuru agent, for tests and for trying it by hand.

    tools/mcp_client.py --port 7700 --token TOKEN list
    tools/mcp_client.py --port 7700 --token TOKEN call arm_reach '{"x":0.5,"y":0,"z":0.2}'
"""
import argparse
import json
import urllib.error
import urllib.request


class Client:
    def __init__(self, port, token, timeout=60):
        self.url, self.token, self.timeout, self.next = f"http://127.0.0.1:{port}/mcp", token, timeout, 0

    def request(self, method, params=None, notify=False):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        if not notify:
            self.next += 1
            message["id"] = self.next
        headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
        if self.token:
            headers["Authorization"] = f"Bearer {self.token}"
        call = urllib.request.Request(self.url, json.dumps(message).encode(), headers)
        with urllib.request.urlopen(call, timeout=self.timeout) as reply:
            body = reply.read()
        return json.loads(body) if body else None

    def start(self):
        reply = self.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                            "clientInfo": {"name": "emuru-client", "version": "1"}})
        self.request("notifications/initialized", notify=True)
        return reply["result"]

    def tools(self):
        return self.request("tools/list")["result"]["tools"]

    def call(self, name, arguments=None):
        """(worked, text)"""
        reply = self.request("tools/call", {"name": name, "arguments": arguments or {}})
        if "error" in reply:
            return False, reply["error"]["message"]
        return not reply["result"]["isError"], reply["result"]["content"][0]["text"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=7700)
    parser.add_argument("--token", required=True)
    parser.add_argument("command", choices=["list", "call"])
    parser.add_argument("name", nargs="?")
    parser.add_argument("arguments", nargs="?", default="{}")
    options = parser.parse_args()
    client = Client(options.port, options.token)
    try:
        client.start()
        if options.command == "list":
            for tool in client.tools():
                print(f"{tool['name']:16} {tool['description']}")
            return 0
        worked, text = client.call(options.name, json.loads(options.arguments))
    except urllib.error.HTTPError as error:
        print(f"HTTP {error.code} {error.reason}")
        return 1
    print(text)
    return 0 if worked else 1


if __name__ == "__main__":
    raise SystemExit(main())
