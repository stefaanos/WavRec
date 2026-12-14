#!/usr/bin/env python3
"""Writes plugins/WavRec/skins/ : the hand-written MPC screen for WavRec (big buttons, timer, meters).

Usage: python make_skins.py <folder with the generated base skin (gen_ui.py output)>
Re-run it after changing the layout, then rebuild the plugin. The base folder only supplies the stock
knob film strips and overlay definitions that every MPC skin reuses.
"""
import copy, json, os, shutil, sys
from PIL import Image, ImageDraw, ImageFont

BASE = sys.argv[1]
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "skins")
if os.path.isdir(OUT):
    shutil.rmtree(OUT)
os.makedirs(OUT)
for f in ("knob_bi.png", "knob_uni.png"):
    shutil.copy(os.path.join(BASE, f), OUT)
base = json.load(open(os.path.join(BASE, "TUI.json")))["pageData"]
base_defs = {d["key"]: d["value"] for d in base["componentDefinitions"]["localComponentDefinitions"]}

BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
BG, RED, BLUE = "ff1e1d1e", "ffd31145", "ff1f6fd1"

# ------------------------------------------------------------------ images
def rgb(h): h = h[2:] if len(h) == 8 else h; return tuple(int(h[i:i+2], 16) for i in (0, 2, 4))

def button(name, w, h, text, on, color, icon=None):
    S = 2                                           # draw at 2x, shrink: smooth edges
    im = Image.new("RGBA", (w * S, h * S), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    fill = rgb(color) if on else (42, 41, 42)
    line = (255, 255, 255) if on else (85, 85, 88)
    d.rounded_rectangle((3 * S, 3 * S, (w - 3) * S, (h - 3) * S), radius=18 * S, fill=fill, outline=line, width=(4 if on else 3) * S)
    fg = (255, 255, 255) if on else (140, 140, 144)
    size = int(h * 0.40)
    font = ImageFont.truetype(BOLD, size * S)
    while d.textlength(text, font=font) > (w - (110 if icon else 30)) * S and size > 18:
        size -= 2; font = ImageFont.truetype(BOLD, size * S)
    tw = d.textlength(text, font=font)
    ix = 0
    if icon:
        ix = int(h * 0.50)
        total = ix + tw / S + 16
        x0 = (w - total) / 2
        cy = h / 2; r = h * 0.17
        icol = fg if icon == "stop" else ((255, 255, 255) if on else (211, 17, 69))
        if icon == "stop": d.rectangle(((x0 + 4) * S, (cy - r) * S, (x0 + 4 + 2 * r) * S, (cy + r) * S), fill=icol)
        else:              d.ellipse(((x0 + 4) * S, (cy - r) * S, (x0 + 4 + 2 * r) * S, (cy + r) * S), fill=icol)
        tx = (x0 + ix + 12) * S
    else:
        tx = (w * S - tw) / 2
    d.text((tx, h * S / 2), text, font=font, fill=fg, anchor="lm")
    im.resize((w, h), Image.LANCZOS).save(os.path.join(OUT, name))

def meter(name, w, h, lit):
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    seg, gap = 7, 3
    x = 0
    while x + seg <= w:
        frac = (x + seg / 2) / w
        c = (46, 204, 113) if frac < 0.70 else ((241, 196, 15) if frac < 0.90 else (231, 76, 60))
        if not lit: c = tuple(int(v * 0.22) for v in c)
        d.rectangle((x, 0, x + seg - 1, h - 1), fill=c + (255,))
        x += seg + gap
    im.save(os.path.join(OUT, name))

button("stop_off.png", 200, 130, "STOP", False, "ff5a5a5e", "stop")
button("stop_on.png",  200, 130, "STOP", True,  "ff5a5a5e", "stop")
button("rec_off.png",  200, 130, "REC",  False, RED, "rec")
button("rec_on.png",   200, 130, "REC",  True,  RED, "rec")
button("f16_off.png",  210, 100, "16 BIT",   False, BLUE)
button("f16_on.png",   210, 100, "16 BIT",   True,  BLUE)
button("f32_off.png",  210, 100, "32 FLOAT", False, BLUE)
button("f32_on.png",   210, 100, "32 FLOAT", True,  BLUE)

# Locked (greyed) look, shown instead of the live controls while a take is running.
def lock_button(d, S, x, y, w, h, text, selected):
    fill, line, fg = ((72, 72, 76), (150, 150, 156), (200, 200, 205)) if selected else ((36, 35, 36), (66, 66, 70), (92, 92, 96))
    d.rounded_rectangle(((x + 3) * S, (y + 3) * S, (x + w - 3) * S, (y + h - 3) * S), radius=18 * S, fill=fill, outline=line, width=3 * S)
    size = int(h * 0.40); font = ImageFont.truetype(BOLD, size * S)
    while d.textlength(text, font=font) > (w - 30) * S and size > 18:
        size -= 2; font = ImageFont.truetype(BOLD, size * S)
    d.text(((x + w / 2) * S, (y + h / 2) * S), text, font=font, fill=fg, anchor="mm")

S2 = 2
strip = Image.new("RGBA", (430 * S2, 200 * S2), (0, 0, 0, 0)); sd = ImageDraw.Draw(strip)
for frame, sel in enumerate((0, 1)):                      # frame 0 = 16 bit selected, frame 1 = 32 float selected
    lock_button(sd, S2, 0,   frame * 100, 210, 100, "16 BIT",   sel == 0)
    lock_button(sd, S2, 220, frame * 100, 210, 100, "32 FLOAT", sel == 1)
strip.resize((430, 200), Image.LANCZOS).save(os.path.join(OUT, "fmt_locked.png"))

nl = Image.new("RGBA", (537 * S2, 100 * S2), (0, 0, 0, 0)); nd = ImageDraw.Draw(nl)
nd.rounded_rectangle((2 * S2, 2 * S2, 535 * S2, 98 * S2), radius=14 * S2, fill=(36, 35, 36), outline=(66, 66, 70), width=3 * S2)
nd.ellipse((16 * S2, 14 * S2, 88 * S2, 86 * S2), outline=(80, 80, 84), width=7 * S2)
nl.resize((537, 100), Image.LANCZOS).save(os.path.join(OUT, "name_locked.png"))

# ------------------------------------------------------------------ JSON helpers
def font(h, style="Bold"): return {"version": 1, "name": "Titillium Web", "style": style, "height": float(h)}
def tstyle(h, colour="ffffffff", just="left verticallyCentred", style="Bold"):
    return {"version": 1, "font": font(h, style), "colour": colour, "justification": just, "case": "Original"}
def bounds(rect, focus="No", show="Show", when="Always", invalid=None):
    b = {"version": 1, "acceptsHWFocus": focus, "showWhenDataModelInvalid": show, "whenVisible": when, "boundsType": "Absolute", "bounds": rect}
    if invalid:
        b["version"] = 2
        b["additionalInvalidatingHandles"] = invalid          # hidden whenever any of these handles is "invalid"
    return b
def entry(name, ctype, data, rect, remap=None, **kw):
    return {"version": 2, "componentData": {"version": 1, "name": name, "type": ctype, "data": data},
            "handle remapping": {"version": 1, "map": [{"key": "Data", "value": remap}] if remap else []},
            "bounds": bounds(rect, **kw)}
def text(name, s, rect, h=28, colour="ffb4b4b8", just="left verticallyCentred", style="Bold", **kw):
    return entry(name, "Label", {"version": 1, "textStyle": tstyle(h, colour, just, style), "type": "Text", "handleName": "Data", "text": s}, rect, **kw)
def value(name, rect, remap, h, colour="ffffffff", just="left verticallyCentred", **kw):
    return entry(name, "Label", {"version": 1, "textStyle": tstyle(h, colour, just), "type": "Value", "handleName": "Data"}, rect, remap, **kw)
FOCUS = lambda r: entry("focus", "Focus", {"version": 1, "backgroundColour": "19ffffff", "outlineColour": "ffd31145", "backgroundInset": 4.0, "outlineThickness": 1.0}, r, when="WhenFocussed")
def custom(actions, comps):
    return {"version": 2, "actions": actions, "backgroundData": {"version": 1, "focussed": {"version": 1, "colour": "00000000", "image": ""}, "unfocussed": {"version": 1, "colour": "00000000", "image": ""}},
            "ignoreMousePresses": False, "disableCoarseDataWheel": False, "componentsData": comps}
def act(on, handler, extra=""): return {"version": 1, "onAction": on, "handler": handler, "handleName": "Data", "additionalData": extra}
RADIO_ACTIONS = [act("Mouse Down", "Q-Link"), act("Enter Pressed", "Show Overlay", "knob overlay")]
MENU_ACTIONS = [act("Mouse Down", "Q-Link"), act("Double Click", "Show Overlay", "menu overlay"), act("Enter Pressed", "Show Overlay", "menu overlay")]

def pair(w_each, h, gap, img0, img1):
    total = w_each * 2 + gap
    def btn(i, imgs, x):
        return entry("btn %d" % i, "Button", {"version": 2, "onImage": imgs[0], "offImage": imgs[1], "buttonId": i, "numButtonsInGroup": 2, "handleName": "Data", "gestureBehaviour": "Instant"}, "%d 0 %d %d" % (x, w_each, h))
    return custom(RADIO_ACTIONS, [FOCUS("0 0 %d %d" % (total, h)), btn(0, img0, 0), btn(1, img1, w_each + gap)]), total

defs = {}
defs["recPair"], recW = pair(200, 130, 10, ("stop_on.png", "stop_off.png"), ("rec_on.png", "rec_off.png"))
defs["fmtPair"], fmtW = pair(210, 100, 10, ("f16_on.png", "f16_off.png"), ("f32_on.png", "f32_off.png"))

# File-name selector: the stock knob (turn the knob / data wheel to step through the names) with a big value text.
nk = copy.deepcopy(base_defs["knobUniMenu"])
nk["componentsData"] = [c for c in nk["componentsData"] if c["componentData"]["name"] != "name"]
for c in nk["componentsData"]:
    n = c["componentData"]["name"]
    if n == "focus": c["bounds"]["bounds"] = "0 0 537 100"
    if n == "knob":  c["bounds"]["bounds"] = "8 5 90 90"
    if n == "value":
        c["componentData"]["data"]["textStyle"] = tstyle(58)
        c["bounds"]["bounds"] = "118 15 410 70"
# No pop-up list: only the touch / knob focus action stays (double-tap and pressing the wheel do nothing).
nk["actions"] = [x for x in nk["actions"] if x["handler"] != "Show Overlay"]
defs["nameKnob"] = nk

# Rec Gain: stock bipolar knob + big value
gk = copy.deepcopy(base_defs["knobBi"])
gk["componentsData"] = [c for c in gk["componentsData"] if c["componentData"]["name"] != "name"]
for c in gk["componentsData"]:
    n = c["componentData"]["name"]
    if n == "focus": c["bounds"]["bounds"] = "0 0 270 130"
    if n == "knob":  c["bounds"]["bounds"] = "10 15 100 100"
    if n == "value":
        c["componentData"]["data"]["textStyle"] = tstyle(54)
        c["bounds"]["bounds"] = "122 35 148 60"
defs["gainKnob"] = gk
for k in ("knob overlay", "knob overlay bipolar", "menu overlay"):
    defs[k] = copy.deepcopy(base_defs[k])
    for c in defs[k]["componentsData"]:                      # overlay widgets need TWO "version" keys (SDK 1.8)
        cd = c["componentData"]
        if cd["type"] in ("MenuOverlay", "KnobOverlay"):
            fixed = {"version": 1 if cd["type"] == "MenuOverlay" else 2, "version#2": 1}
            fixed.update({a: b for a, b in cd["data"].items() if a != "version"})
            cd["data"] = fixed

# ------------------------------------------------------------------ the page
E = []
# Captions are shown as Value labels bound to read-only "Caption" parameters (8..15) whose display text is the caption:
# the MPC does not draw fixed-text ("Text") labels, but it does draw value texts.
CAP = {"RECORDER": 8, "REC GAIN (dB)": 9, "TIMER": 10, "BITRATE": 11, "FILE NAME  (turn the knob)": 12, "RECORDING TO": 13,
       "BITRATE (locked: recording)": 14, "FILE NAME  (locked: recording)": 15}
def cap(name, s, rect, **kw):
    return value(name, rect, "Parameter %d" % CAP[s], 28, colour="ffb4b4b8", **kw)
HDR = lambda n, s, x, y, w=420: cap(n, s, "%d %d %d 34" % (x, y, w))
E += [HDR("h rec", "RECORDER", 63, 4), HDR("h gain", "REC GAIN (dB)", 453, 4, 270), HDR("h time", "TIMER", 733, 4, 267)]
E.append(entry("Record", "recPair", {"version": 1, "handleName": "Data"}, "23 40 %d 130" % recW, "Parameter 1", focus="Yes", show="Hide"))
E.append(entry("Rec Gain", "gainKnob", {"version": 1, "handleName": "Data"}, "453 40 270 130", "Parameter 0", focus="Yes", show="Hide"))
E.append(value("Timer", "723 40 297 130", "Parameter 2", 86, just="horizontallyCentred verticallyCentred"))

# While Record = REC (Parameter 1 at step 1 of 2) the live Format / Name controls are hidden and greyed,
# non-touchable look-alikes are shown instead. While STOP it is the other way round.
STOPPED = ["IndexedEnabling/0/2/Parameter 1"]
RECORDING = ["IndexedEnabling/1/2/Parameter 1"]
E += [cap("h fmt", "BITRATE", "63 186 380 34", invalid=STOPPED), cap("h name", "FILE NAME  (turn the knob)", "463 186 537 34", invalid=STOPPED),
      cap("h fmt lock", "BITRATE (locked: recording)", "63 186 395 34", invalid=RECORDING), cap("h name lock", "FILE NAME  (locked: recording)", "463 186 537 34", invalid=RECORDING)]
E.append(entry("Format", "fmtPair", {"version": 1, "handleName": "Data"}, "23 220 %d 100" % fmtW, "Parameter 3", focus="Yes", show="Hide", invalid=STOPPED))
E.append(entry("Name", "nameKnob", {"version": 1, "handleName": "Data"}, "463 220 537 100", "Parameter 4", focus="Yes", show="Hide", invalid=STOPPED))
E.append(entry("Format locked", "Image", {"version": 2, "imageType": "FilmStrip", "colour": "0", "image": "fmt_locked.png", "numFrames": 2, "handleName": "Data"},
               "23 220 430 100", "Parameter 3", invalid=RECORDING))
E.append(entry("Name locked bg", "Image", {"version": 2, "imageType": "Regular", "colour": "0", "image": "name_locked.png"}, "463 220 537 100", invalid=RECORDING))
E.append(value("Name locked", "581 235 410 70", "Parameter 4", 58, colour="ff8a8a8e", invalid=RECORDING))

E.append(HDR("h file", "RECORDING TO", 23, 346, 977))
E.append(value("Path", "23 382 977 50", "Parameter 5", 36, colour="ffd0d0d4"))
E.append(value("Next File", "23 432 977 96", "Parameter 6", 72))
E.append(value("Space", "240 556 760 64", "Parameter 7", 46, just="right verticallyCentred"))

root = custom([], E)
root["backgroundData"] = {"version": 1, "focussed": {"version": 1, "colour": BG, "image": ""}, "unfocussed": {"version": 1, "colour": BG, "image": ""}}
tab = {"version": 1, "tabName": "REC", "fnKeyIndex": 0, "fnKeySubIndex": 0, "componentDefinition": root,
       "qlinkBoundsData": ["13 0 1017 176", "13 182 988 150"]}

repl = [r for r in base["replacementStrings"] if r["key"] in ("Parameter 1", "Parameter 3", "Parameter 4")]
tui = {"pageData": {"version": 1,
       "componentDefinitions": {"version": 2, "importFiles": [], "localComponentDefinitions": [{"key": k, "value": v} for k, v in defs.items()]},
       "replacementStrings": repl, "info": {"version": 1, "type": "CompleteDescription"}, "tabs": [tab]}}
open(os.path.join(OUT, "TUI.json"), "w").write(json.dumps(tui, indent=2).replace('"version#2"', '"version"'))

# ------------------------------------------------------------------ Q-Links: row 13-16 = Record, Rec Gain; row 9-12 = Format, Name
ql = json.load(open(os.path.join(BASE, "Q-Links.json")))
m = ql["Screen Mode Q-Links"]["map"][0]
m["Bank Direction"] = "RowTopDown"
m["Q-Links"] = {"Q-Link %d" % i: -1 for i in range(1, 17)}
m["Q-Links"].update({"Q-Link 13": 1, "Q-Link 14": 0, "Q-Link 9": 3, "Q-Link 10": 4})
ql["Program Mode Q-Links"] = {"Q-Link %d" % i: -1 for i in range(1, 17)}
ql["Program Mode Q-Links"].update({"Q-Link 1": 1, "Q-Link 2": 0, "Q-Link 3": 3, "Q-Link 4": 4})
json.dump(ql, open(os.path.join(OUT, "Q-Links.json"), "w"), indent=2)
print("wrote", OUT, sorted(os.listdir(OUT)))
