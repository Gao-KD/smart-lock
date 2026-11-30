"""Generate the as-built and improved block diagrams as SVG.

Usage: python3 blocks.py <out_dir>
Render to PNG with tools/render.js (Playwright + Chromium).
Box style: solid = read from the photo, dashed amber = inferred,
dashed grey = empty footprint, blue = changed in the improved version.
"""
import sys

ST = {
    "ok": ('#e8f7ee', '#1f9d55', ''),
    "inf": ('#fff6e0', '#d48a00', '6 4'),
    "unk": ('#fdecec', '#d33', '6 4'),
    "dnp": ('#f2f2f2', '#999', '3 4'),
    "new": ('#e6f0ff', '#2563eb', ''),
}


def box(x, y, w, h, k, *lines):
    f, s, dash = ST[k]
    out = [f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="8" fill="{f}" stroke="{s}" stroke-width="2" stroke-dasharray="{dash}"/>']
    ty = y + h / 2 - (len(lines) - 1) * 11 + 6
    for i, t in enumerate(lines):
        wt = 'bold' if i == 0 else 'normal'
        sz = 17 if i == 0 else 14
        out.append(f'<text x="{x + w / 2}" y="{ty + i * 22}" text-anchor="middle" font-size="{sz}" font-weight="{wt}">{t}</text>')
    return "\n".join(out)


def line(pts, label="", k="ok", lx=None, ly=None):
    col = {"ok": "#333", "inf": "#d48a00", "dnp": "#999", "new": "#2563eb"}[k]
    dash = '' if k in ("ok", "new") else '6 4'
    d = "M" + " L".join(f"{x},{y}" for x, y in pts)
    out = [f'<path d="{d}" fill="none" stroke="{col}" stroke-width="2" stroke-dasharray="{dash}" marker-end="url(#a{k})"/>']
    if label:
        if lx is None:
            (x0, y0), (x1, y1) = pts[-2], pts[-1]
            lx, ly = (x0 + x1) / 2, (y0 + y1) / 2 - 6
        out.append(f'<text x="{lx}" y="{ly}" text-anchor="middle" font-size="13" fill="{col}">{label}</text>')
    return "\n".join(out)


def svg(title, body, legend):
    marks = "".join(
        f'<marker id="a{k}" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse"><path d="M0,0 L10,5 L0,10 z" fill="{c}"/></marker>'
        for k, c in {"ok": "#333", "inf": "#d48a00", "dnp": "#999", "new": "#2563eb"}.items())
    leg = []
    x = 30
    for k, t in legend:
        f, s, dash = ST[k]
        leg.append(f'<rect x="{x}" y="64" width="26" height="18" rx="4" fill="{f}" stroke="{s}" stroke-width="2" stroke-dasharray="{dash}"/><text x="{x + 34}" y="79" font-size="14">{t}</text>')
        x += 190
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="1400" height="900" viewBox="0 0 1400 900" font-family="WenQuanYi Zen Hei, sans-serif">
<defs>{marks}</defs><rect width="1400" height="900" fill="#fff"/>
<text x="30" y="42" font-size="26" font-weight="bold">{title}</text>
{''.join(leg)}
{body}
</svg>'''


def as_built():
    b = [
        # power
        box(30, 130, 170, 60, "inf", "J4 电源", "电池，2P"),
        box(30, 230, 170, 60, "inf", "J3 USB 5V", "外部 USB 线，2P"),
        box(260, 130, 150, 60, "inf", "D3 二极管", "SMA，防反接?"),
        box(260, 230, 150, 60, "inf", "D2 二极管", "SOD-123"),
        box(470, 170, 170, 80, "ok", "VBAT", "47µF/25V 电解", "TP: VBAT"),
        box(700, 120, 190, 70, "inf", "U12/U1 稳压", "→ 3V3（TP: 3V3）"),
        box(950, 120, 190, 70, "inf", "Q1 开关?", "→ 3V3_SYS（TP）"),
        box(700, 230, 190, 70, "dnp", "U3 + L2 + C9", "5V 电源（空位）"),
        box(950, 230, 190, 70, "dnp", "J11 人脸口", "空位，R53/R54"),
        box(1190, 230, 180, 70, "dnp", "U6", "空位，用途待查"),
        box(700, 340, 190, 70, "inf", "U5 L9110S?", "双极型 H 桥"),
        box(950, 340, 190, 70, "inf", "J2 电机", "4P"),
        # MCU
        box(470, 470, 260, 120, "inf", "U2 主控 SoC", "Silicon Labs EFR32?", "QFN48，X1 晶振", "7 针烧录口"),
        box(800, 470, 170, 60, "inf", "L1/C6/C7", "π 匹配"),
        box(1030, 470, 170, 60, "unk", "天线?", "照片上没找到"),
        box(800, 560, 170, 60, "unk", "U8 SOP8", "功放/语音?"),
        box(1030, 560, 170, 60, "inf", "J12 喇叭", "2P"),
        box(80, 450, 240, 80, "inf", "J7 指纹", "6P 立式"),
        box(80, 620, 240, 90, "inf", "U10 NFC 读卡", "QFN32 + X2 27.12M?", "EMC 滤波 + 匹配"),
        box(80, 770, 240, 70, "ok", "NFC 线圈", "PCB 走线，5/8 键四周"),
        box(470, 680, 260, 80, "unk", "U9 TSSOP24 / U11 QFN32", "触摸 / LED 驱动（待查）"),
        box(800, 680, 260, 80, "ok", "12 键触摸焊盘", "+ 12 颗背光 LED D5–D16"),
        box(800, 790, 260, 60, "ok", "测试点", "3V3 / 3V3_SYS / 5V / VBAT / G"),
    ]
    l = [
        line([(200, 160), (260, 160)]), line([(200, 260), (260, 260)]),
        line([(410, 160), (470, 195)]), line([(410, 260), (470, 225)]),
        line([(640, 190), (700, 155)]), line([(890, 155), (950, 155)], k="inf"),
        line([(640, 215), (700, 265)], k="dnp"), line([(890, 265), (950, 265)], k="dnp"),
        line([(640, 235), (670, 235), (670, 375), (700, 375)]), line([(890, 375), (950, 375)]),
        line([(890, 175), (920, 175), (920, 440), (600, 440), (600, 470)], "3V3", k="inf", lx=640, ly=434),
        line([(730, 500), (800, 500)]), line([(970, 500), (1030, 500)], k="inf"),
        line([(730, 560), (765, 560), (765, 590), (800, 590)], k="inf"), line([(970, 590), (1030, 590)], k="inf"),
        line([(470, 500), (320, 490)], "UART?", k="inf"),
        line([(470, 560), (320, 650)], "SPI/I²C?", k="inf"),
        line([(200, 710), (200, 770)]),
        line([(600, 590), (600, 680)], "I²C/GPIO?", k="inf", lx=650, ly=640),
        line([(730, 720), (800, 720)]),
        line([(700, 470), (700, 455), (760, 455), (760, 410)], "IN1/IN2?", k="inf", lx=820, ly=432),
    ]
    return svg("出货板还原框图（照片推断，连线待万用表确认）", "\n".join(b + l),
               [("ok", "照片上读到"), ("inf", "推断，需确认"), ("unk", "看不清"), ("dnp", "空位")])


def improved():
    b = [
        box(30, 130, 170, 60, "inf", "J4 电源", "电池，2P"),
        box(30, 230, 170, 60, "new", "J3 USB 5V", "改 3P 或换间距，防插错"),
        box(260, 120, 170, 80, "new", "背靠背 P-MOS", "防反接 + 防反灌", "替代 D3"),
        box(260, 230, 170, 60, "new", "TVS + 肖特基", "USB 输入保护"),
        box(490, 160, 170, 100, "new", "VBAT", "≥220µF 低漏电", "聚合物/陶瓷组", "16V 足够"),
        box(720, 110, 200, 70, "new", "低 Iq 降压 3V3", "Iq ≤ 5µA，宽输入"),
        box(980, 110, 200, 70, "new", "负载开关 ×2", "3V3_NFC / 3V3_FP"),
        box(720, 220, 200, 70, "dnp", "5V 降压（人脸版）", "保留空位，带 EN"),
        box(980, 220, 200, 70, "dnp", "J11 人脸口", "保留"),
        box(720, 330, 200, 80, "new", "DRV8837 MOS H 桥", "+ 0.22Ω 电流采样", "替代 L9110S"),
        box(980, 330, 200, 70, "ok", "J2 电机", "堵转靠电流判断"),
        box(1200, 110, 180, 70, "new", "电池电压采样", "开关分压，零漏电"),
        box(490, 470, 260, 120, "ok", "U2 主控 SoC", "沿用现有 EFR32", "（或换 FG28 走 433）", "调试口改 Tag-Connect"),
        box(820, 470, 200, 60, "new", "天线 + 匹配", "按网关空口确定"),
        box(820, 560, 200, 60, "inf", "功放 + 喇叭", "关断脚接主控"),
        box(80, 450, 260, 80, "ok", "J7 指纹", "TOUCH 脚唤醒，主电源可断"),
        box(80, 620, 260, 90, "new", "NFC 读卡", "LPCD 低功耗寻卡", "IRQ 唤醒主控"),
        box(80, 770, 260, 70, "new", "NFC 线圈", "背面加铁氧体隔磁片"),
        box(490, 680, 260, 80, "inf", "触摸控制器", "I²C + INT，待机 ≤10µA"),
        box(820, 680, 260, 80, "new", "背光 LED", "低边 MOS 统一开关 + PWM"),
        box(820, 790, 260, 60, "new", "外露接口 ESD", "J2/J3/J7/J12 加 TVS"),
    ]
    l = [
        line([(200, 160), (260, 160)], k="new"), line([(200, 260), (260, 260)], k="new"),
        line([(430, 160), (490, 190)], k="new"), line([(430, 260), (490, 230)], k="new"),
        line([(660, 180), (720, 145)], k="new"), line([(920, 145), (980, 145)], k="new"),
        line([(660, 220), (720, 255)], k="dnp"), line([(920, 255), (980, 255)], k="dnp"),
        line([(660, 245), (690, 245), (690, 370), (720, 370)], k="new"), line([(920, 370), (980, 370)], k="new"),
        line([(660, 175), (690, 175), (690, 90), (1290, 90), (1290, 110)], k="new"),
        line([(920, 165), (950, 165), (950, 440), (620, 440), (620, 470)], "3V3", k="new", lx=660, ly=434),
        line([(750, 500), (820, 500)], k="new"), line([(750, 560), (785, 560), (785, 590), (820, 590)]),
        line([(490, 500), (340, 490)], "UART"), line([(490, 560), (340, 650)], "SPI + IRQ", k="new"),
        line([(210, 710), (210, 770)]),
        line([(620, 590), (620, 680)], "I²C + INT", lx=670, ly=640),
        line([(750, 720), (820, 720)], k="new"),
        line([(720, 470), (720, 455), (780, 455), (780, 410)], "IN1/IN2 + ISENSE", k="new", lx=860, ly=432),
    ]
    return svg("改进版框图（同尺寸改版，蓝色为改动）", "\n".join(b + l),
               [("ok", "沿用"), ("new", "改动/新增"), ("inf", "沿用，待确认"), ("dnp", "保留空位")])


if __name__ == "__main__":
    out = sys.argv[1]
    open(f"{out}/as_built_blocks.svg", "w").write(as_built())
    open(f"{out}/improved_blocks.svg", "w").write(improved())
