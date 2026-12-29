"""Render two google-pprof --collapsed CPU profiles as a static SVG."""

from collections import Counter
from pathlib import Path
import re
import sys
from xml.etree import ElementTree as ET


def label(name):
    if name.startswith("0x"):
        return "unresolved"
    if "(anonymous namespace)::scheduler" in name:
        return "scheduler"
    if "pulse::Queue::" in name and name.startswith(("pulse::Queue::", "pulse::Admission pulse::Queue::")):
        return "Queue::" + re.split(r"[<(]", name.split("pulse::Queue::")[1])[0]
    if "_Rb_tree" in name:
        return "std::tree"
    if "std::vector" in name:
        return "std::vector"
    if "basic_string" in name:
        return "std::string"
    return re.split(r"[<(]", name)[0][:55] or "other"


def read(path):
    counts = Counter()
    for line in path.read_text().splitlines():
        frames, count = line.rsplit(" ", 1)
        stack = [label(s) for s in frames.split(";")]
        if "scheduler" not in stack:
            continue
        path_names = []
        for frame in stack[stack.index("scheduler"):]:
            if not path_names or frame != path_names[-1]:
                path_names.append(frame)
                counts[tuple(path_names)] += int(count)
    if not counts:
        raise ValueError(f"No symbolized scheduler samples in {path}")
    return counts


def draw(svg, y, title, counts):
    total = counts[("scheduler",)]
    height = max(map(len, counts)) * 25
    ET.SubElement(svg, "text", x="20", y=str(y + 18), fill="#173047",
                  style="font:bold 16px sans-serif").text = f"{title}  /  {total:,} samples"
    x = Counter()
    for stack, n in sorted(counts.items()):
        left = x[stack[:-1]]
        x[stack] = left
        x[stack[:-1]] += n
        top = y + 32 + height - len(stack) * 25
        width = 1060 * n / total
        start = 20 + 1060 * left / total
        color = "#ffbf79" if stack[-1].startswith("Queue::") else "#94d8cd"
        g = ET.SubElement(svg, "g")
        ET.SubElement(g, "title").text = f"{' / '.join(stack)} ({n} samples, {n/total:.1%})"
        ET.SubElement(g, "rect", x=f"{start:.2f}", y=str(top), width=f"{width:.2f}",
                      height="25", fill=color, stroke="white", **{"stroke-width": "0.7"})
        room = int((width - 12) / 8)
        if room >= 4:
            caption = f"{stack[-1]} {n/total:.1%}"
            if len(caption) > room:
                caption = caption[:room-1] + "…"
            ET.SubElement(g, "text", x=f"{start+6:.2f}", y=str(top + 17),
                          style="font:12px monospace", fill="#132f43").text = caption
    return y + height + 64


def main(folder):
    svg = ET.Element("svg", xmlns="http://www.w3.org/2000/svg", width="1100")
    ET.SubElement(svg, "title").text = "PulseRoute weighted fair queueing CPU samples"
    bg = ET.SubElement(svg, "rect", width="1100", fill="#f7fafc")
    y = 16
    for version in ("before", "after"):
        y = draw(svg, y, "WFQ " + version, read(folder / f"{version}.folded"))
    svg.set("height", str(y))
    svg.set("viewBox", f"0 0 1100 {y}")
    bg.set("height", str(y))
    ET.indent(svg)
    ET.ElementTree(svg).write(folder / "wfq.svg", encoding="utf-8")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
