"""Draw labelled boxes on the shipping-board photos.

Usage: python3 annotate.py <board_top.jpg> <board_front.jpg> <out_dir>
Box coordinates are in the 1500x2000 display space of the portrait photos.
Colours: green = read from the board, amber = inferred, red = unknown,
grey = empty footprint (not fitted on this unit).
"""
import sys
from PIL import Image, ImageDraw, ImageFont, ImageOps

FONT = "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc"
COL = {"ok": (40, 200, 90), "inf": (255, 170, 0), "unk": (240, 60, 60), "dnp": (170, 170, 170)}

TOP = [  # (x0, y0, x1, y1, kind, label)
    (838, 1285, 985, 1440, "inf", "U2 主控 SoC QFN48（Silicon Labs logo，型号待读）"),
    (840, 1468, 918, 1525, "ok", "X1 主晶振 3225"),
    (990, 1365, 1065, 1450, "inf", "L1/C6/C7/C50 射频匹配?"),
    (495, 1165, 610, 1280, "inf", "U10 NFC 读卡 QFN32（FM175xx 同类?）"),
    (420, 1195, 470, 1278, "ok", "X2 27.12 MHz?（印 27M）"),
    (455, 925, 640, 1160, "inf", "C24–C33 L4 L5 R32 R33：NFC EMC 滤波+匹配"),
    (825, 1065, 930, 1175, "unk", "U11 QFN32 型号看不清"),
    (780, 135, 925, 245, "unk", "U9 TSSOP24（触摸/LED 驱动?）"),
    (745, 1480, 840, 1615, "inf", "U5 SOP8 印 L9110S? 电机 H 桥"),
    (640, 1480, 740, 1615, "unk", "U8 SOP8 型号看不清"),
    (640, 1150, 740, 1340, "inf", "U12/U1 稳压 3V3?"),
    (700, 1120, 760, 1180, "inf", "Q1 MOS（负载开关?）"),
    (255, 1140, 335, 1330, "inf", "J7 6P 指纹"),
    (265, 1330, 385, 1450, "ok", "47µF/25V 电解（VBAT）"),
    (260, 1450, 385, 1515, "inf", "D3 防反接/或门二极管"),
    (245, 1510, 435, 1740, "inf", "J4 电源（电池）"),
    (465, 1555, 615, 1710, "inf", "J3 USB 5V 输入"),
    (555, 1470, 600, 1555, "inf", "D2 USB 二极管"),
    (645, 1620, 820, 1670, "ok", "7 针烧录口"),
    (860, 1560, 1010, 1710, "inf", "J12 喇叭"),
    (1065, 1465, 1210, 1710, "inf", "J2 电机"),
    (415, 1340, 520, 1460, "dnp", "C9 空位"),
    (520, 1340, 630, 1440, "dnp", "L2 空位"),
    (650, 1350, 720, 1440, "dnp", "U3 空位"),
    (305, 145, 500, 245, "dnp", "U6 空位"),
    (500, 145, 700, 245, "dnp", "J11 人脸口 空位"),
    (365, 295, 460, 365, "ok", "D5–D16：12 颗按键背光 LED（1206），这是其中 D16"),
]

FRONT = [
    (500, 580, 950, 1145, "inf", "NFC 天线线圈（PCB 走线，围住 5/8 键）"),
    (320, 380, 1130, 1290, "ok", "12 键电容触摸焊盘 + 透光孔"),
    (700, 1395, 800, 1460, "ok", "TP 3V3_SYS"),
    (395, 1655, 470, 1720, "ok", "TP 3V3"),
    (920, 1545, 1020, 1600, "ok", "TP 5V"),
    (1040, 1630, 1170, 1710, "ok", "TP VBAT"),
    (935, 1745, 1000, 1790, "ok", "TP GND"),
]


def draw(path, boxes, out, note):
    im = ImageOps.exif_transpose(Image.open(path)).convert("RGB")
    im = im.resize((1500, 2000), Image.LANCZOS)
    d = ImageDraw.Draw(im)
    tag = ImageFont.truetype(FONT, 26)
    for n, (x0, y0, x1, y1, k, lab) in enumerate(boxes, 1):
        b = [x0, y0, x1, y1]
        if k == "dnp":
            for i in range(x0, x1, 16):
                d.line([i, y0, min(i + 8, x1), y0], COL[k], 4)
                d.line([i, y1, min(i + 8, x1), y1], COL[k], 4)
            for j in range(y0, y1, 16):
                d.line([x0, j, x0, min(j + 8, y1)], COL[k], 4)
                d.line([x1, j, x1, min(j + 8, y1)], COL[k], 4)
        else:
            d.rectangle(b, outline=COL[k], width=4)
        t = str(n)
        tb = d.textbbox((0, 0), t, font=tag)
        w, h = tb[2] - tb[0] + 12, tb[3] - tb[1] + 12
        d.rectangle([x0, y0, x0 + w, y0 + h], fill=COL[k])
        d.text((x0 + 6, y0 + 2), t, font=tag, fill=(0, 0, 0))
    W = 1500 + 900
    canvas = Image.new("RGB", (W, 2000), (255, 255, 255))
    canvas.paste(im, (0, 0))
    d = ImageDraw.Draw(canvas)
    hf = ImageFont.truetype(FONT, 40)
    lf = ImageFont.truetype(FONT, 30)
    x = 1530
    d.text((x, 30), note, font=hf, fill=(0, 0, 0))
    y = 100
    for k, t in [("ok", "照片上读到"), ("inf", "推断，需确认"), ("unk", "看不清"), ("dnp", "空位（本板未贴）")]:
        d.rectangle([x, y, x + 34, y + 34], fill=COL[k])
        d.text((x + 46, y), t, font=lf, fill=(0, 0, 0))
        y += 46
    y += 30
    for n, (*_, k, lab) in enumerate(boxes, 1):
        d.rectangle([x, y, x + 46, y + 40], fill=COL[k])
        d.text((x + 6, y + 4), str(n), font=lf, fill=(0, 0, 0))
        # wrap long labels
        line, lines = "", []
        for ch in lab:
            if d.textlength(line + ch, font=lf) > 800:
                lines.append(line); line = ""
            line += ch
        lines.append(line)
        for i, ln in enumerate(lines):
            d.text((x + 60, y + 4 + i * 38), ln, font=lf, fill=(0, 0, 0))
        y += 38 * len(lines) + 14
    canvas.save(out, quality=88)


if __name__ == "__main__":
    top, front, outdir = sys.argv[1:4]
    draw(top, TOP, f"{outdir}/board_top_annotated.jpg", "元件面（照片原始方向）")
    draw(front, FRONT, f"{outdir}/board_front_annotated.jpg", "按键面（相对元件面左右镜像）")
