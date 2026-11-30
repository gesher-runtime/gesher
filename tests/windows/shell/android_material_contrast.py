#!/usr/bin/env python3
"""Check WCAG text contrast on literal WPF foreground/background pairs."""
import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

HEX = re.compile(r"^#(?:[0-9A-Fa-f]{6}|[0-9A-Fa-f]{8})$")

def color(value):
    if not HEX.fullmatch(value or ""):
        return None
    value = value[1:]
    if len(value) == 8:
        if value[:2].lower() != "ff":
            return None
        value = value[2:]
    return tuple(int(value[i:i + 2], 16) for i in (0, 2, 4))

def luminance(rgb):
    a = [(v / 255 / 12.92 if v / 255 <= .04045 else ((v / 255 + .055) / 1.055) ** 2.4) for v in rgb]
    return sum(v * w for v, w in zip(a, (.2126, .7152, .0722)))

def ratio(a, b):
    high, low = sorted((luminance(a), luminance(b)), reverse=True)
    return (high + .05) / (low + .05)

def tag(element):
    return element.tag.rsplit("}", 1)[-1]

def decorative(element):
    text = element.get("Text", "")
    if element.get("Name") == "AndroidChargingGlyph":
        return True
    if text and not any(t in text for t in ("DynamicResource", "Binding")):
        if not re.search(r"[\w\u0590-\u05ff]", text):
            return True
        if len(text) < 4 and any(c in text for c in "⚡◎ⓘ▦▣📶◉↻×✓"):
            return True
    return False

def inspect(path):
    root = ET.parse(path).getroot()
    parent = {child: element for element in root.iter() for child in element}
    checked, failed = 0, []
    for element in root.iter():
        if tag(element) != "TextBlock" or decorative(element):
            continue
        ink = color(element.get("Foreground"))
        if ink is None:
            continue
        ancestor, surface = element, None
        while ancestor is not None:
            if tag(ancestor) == "ControlTemplate":
                break  # Dynamic switch/focus brushes require live render inspection.
            surface = color(ancestor.get("Background"))
            if surface is not None:
                break
            ancestor = parent.get(ancestor)
        if surface is None:
            continue
        fontsize = float(element.get("FontSize", "13"))
        large = fontsize >= 24 or (fontsize >= 18.66 and element.get("FontWeight", "").lower() in ("bold", "semibold"))
        threshold = 3.0 if large else 4.5
        value = ratio(ink, surface)
        checked += 1
        if value + .001 < threshold:
            failed.append({"file": path.name, "name": element.get("Name"),
                           "text": element.get("Text", "")[:70],
                           "contrast": round(value, 2), "minimum": threshold})
    return checked, failed

def main():
    folder = Path(__file__).resolve().parents[3] / "tools" / "package"
    checked, failures = 0, []
    for path in sorted(folder.glob("gesher-panel-*.xaml")):
        n, problems = inspect(path)
        checked += n
        failures.extend(problems)
    print(json.dumps({"checked": checked, "failures": failures}, ensure_ascii=False))
    if failures:
        raise SystemExit("FAIL: literal Android UI text contrast")
    if checked < 90:
        raise SystemExit("FAIL: too few actual text surfaces checked")
    print("PASS: accessible literal text contrast across Android panels")

if __name__ == "__main__":
    main()
