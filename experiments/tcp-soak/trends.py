from statistics import median


def chart(out, series, mem, elapsed):
    if elapsed < 25:
        return False
    panels = []
    for k, label in [
        ("direct", "Direct"),
        ("churn", "Churn"),
        ("asan", "ASan churn"),
        ("runtime", "TSan runtime"),
    ]:
        data = series[k]
        panels.extend(
            [
                (
                    label + " / s",
                    [(float(i["elapsed"]), float(i["rate"])) for i in data if i["final"] == "0"],
                ),
                (
                    label + " RSS, MiB",
                    [
                        (float(i["elapsed"]), int(i["rss_kib"]) / 1024)
                        for i in mem
                        if i["worker"] == k and float(i["elapsed"]) > 1
                    ],
                ),
            ]
        )
    for p, key in [("p50", "p50_ns"), ("p99", "p99_ns")]:
        panels.append(
            (
                "Direct " + p + ", ns",
                [
                    (float(i["elapsed"]), int(i[key]))
                    for i in series["direct"]
                    if i["final"] == "0" and int(i["samples"])
                ],
            )
        )
    if any(len(d) < 2 for _, d in panels):
        return False
    unit, scale = ("h", 3600) if elapsed >= 3600 else ("min", 60) if elapsed >= 120 else ("s", 1)
    end = elapsed / scale
    parts = [
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1120 1010" width="1120" height="1010" font-family="system-ui,sans-serif" font-size="13" fill="#304554">',
        '<rect width="100%" height="100%" fill="#f6f9fc"/>',
        '<text x="25" y="34" font-size="20" font-weight="bold">Aloe  /  Workload trends</text>',
        '<text x="1090" y="34" text-anchor="end">Time since start in '
        + unit
        + "  ·  Independent vertical scales</text>",
    ]
    for i, (label, d) in enumerate(panels):
        x, y = 108 + i % 2 * 550, 96 + i // 2 * 190
        col = ["#157773", "#3055af", "#c05726", "#69368d", "#364867"][i // 2]
        values = [v for t, v in d]
        lo, hi = min(values), max(values)
        pad = max((hi - lo) * 0.06, median(values) * 0.015, 0.05)
        lo = max(lo - pad, 0)
        hi += pad
        parts.append(f'<text x="{x - 82}" y="{y - 16}" font-weight="bold" font-size="16">{label}</text>')
        for j in range(3):
            yy = y + j * 60
            tick = hi - j * 0.5 * (hi - lo)
            parts.append(
                f'<path d="M{x} {yy}h420" stroke="#d5e0e9"/><text x="{x - 10}" y="{yy + 4}" text-anchor="end">{tick:,.2f}</text>'
            )
        for j in range(5):
            parts.append(
                f'<text x="{x + 105 * j}" y="{y + 140}" text-anchor="middle">{end * j / 4:.2f}</text>'
            )
        pts = " ".join(f"{x + t * 420 / elapsed:.1f},{y + 120 * (hi - v) / (hi - lo):.1f}" for t, v in d)
        parts.append(f'<polyline points="{pts}" stroke="{col}" stroke-width="1.4" fill="none"/>')
    tmp = out / "trends.tmp"
    tmp.write_text("".join(parts) + "</svg>")
    tmp.replace(out / "trends.svg")
    return True
