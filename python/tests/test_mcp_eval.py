from __future__ import annotations

import json

from room.mcp_server import _call_tool


def test_room_python_eval_echoes_code_and_stdout():
    out = _call_tool(
        "room_python_eval",
        {"code": "print('hello-layout')\nresult = {'n': 1}\n"},
    )
    assert not out.get("isError")
    text = out["content"][0]["text"]
    payload = json.loads(text)
    assert "print('hello-layout')" in payload["code"]
    assert "hello-layout" in payload["stdout"]
    assert payload["result"] == {"n": 1}


def test_room_python_eval_ok_without_result():
    out = _call_tool("room_python_eval", {"code": "x = 1 + 1\n"})
    assert not out.get("isError")
    payload = json.loads(out["content"][0]["text"])
    assert payload["code"].strip() == "x = 1 + 1"
    assert payload["ok"] is True
    assert "result" not in payload
