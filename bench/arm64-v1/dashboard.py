"""Render a portable offline HTML file. No network resources or web server needed."""

import json
from pathlib import Path


def render(reports):
    tpl = Path(__file__).with_name("dashboard.html").read_text(encoding="utf-8")
    raw = json.dumps(reports, ensure_ascii=False, allow_nan=False, separators=(",", ":"))
    raw = raw.replace("&", r"\u0026").replace("<", r"\u003c").replace(">", r"\u003e")
    return tpl.replace("@@REPORT_DATA@@", raw)
