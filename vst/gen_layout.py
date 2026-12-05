#!/usr/bin/env python3
"""Writes layout.conf: Acid's Force-Look (1.3.0, after mpc-vst-rattler 1.1) in acid yellow on black.

Large type and touch targets, a page of its own per tab (gradient, light rays, dark panels with a yellow outline),
arc knobs, big rounded buttons and option segments. force_look.py (vst.json "skin_post") repaints the images the
generator makes and draws the #@title / #@frame / #@text lines; coordinates in shadow pixels (x 0-1280, y 86-714).

Tabs: SEQ A / SEQ B (two rows of six knobs, GENERATE / MUTATE / DIR / REGEN in the title band), EDIT A / EDIT B (the
16-step editor from upstream 2.0, on the new page), MOD (two LFOs), GLOBAL (key, timing, presets and TO CLIP).
Q-Links carry knobs and selectors only, as before; triggers stay on the touchscreen and on MIDI CC.
Run: python3 gen_layout.py > layout.conf
"""

LOOK = ("bg_top=141100 bg_bottom=3d3200 glow=f5c400 ray1=f5c400 ray2=9a7a00 ray_alpha=34 panel=0a0800 panel_alpha=175 "
        "frame=f5c400 frame_text=141100 title=ffe066 sub=f5c400 text=fff6cc knob_face=2a2400 knob_rim=8a6d00 "
        "knob_track=4a3f00 knob_arc=f5c400 pointer=ffffff slider_track=4a3f00 slider_fill=f5c400 slider_cap=ffffff "
        "slider_cap_line=2a2400 btn=c42a14 btn_ring=ff7a5c btn_text=ffffff btn_down=ffe066 btn_down_text=141100 "
        "seg=2a2400 seg_ring=8a6d00 seg_text=fff6cc seg_on=f5c400 seg_on_ring=ffffff seg_on_text=141100 "
        "pill_off=2a2400 pill_on=f5c400 pill_dot=ffffff list=0a0800 list_ring=f5c400 opt=1f1a00 opt_text=fff6cc "
        "opt_on=f5c400 opt_on_text=141100")
SUB = 'sub="ACID 1.3"'
out = []
w = out.append

w("""# Acid MPC skin layout, Force-Look (1.3.0, after mpc-vst-rattler 1.1): written by gen_layout.py, edit that.
# Acid yellow on black, large type and touch targets; force_look.py (vst.json "skin_post") repaints the generator's
# images and draws the #@title / #@frame / #@text lines (comments for the generator).
# Shared by both variants: ../vst-fx (Acid FX, insert effect) uses this file unchanged.
style=plain
font_label=fonts/DejaVuSans-Bold.ttf
label_scale=1.35
scale_names=1
theme_bg=2a2300
theme_ink=ffffff
theme_ink_dim=ffe066
theme_accent=f5c400
theme_lcd=0a0800
theme_panel=2a2300
theme_box=2a2300
theme_accent_hi=ffffff
theme_ink_faint=2a2300""")
w("#@look " + LOOK)

KX = [118, 326, 534, 742, 950, 1158]   # six knob columns


def seq(s):
    S = s.upper()
    w("")
    w("[tab SEQ %s]" % S)
    w('#@title text="SEQ %s" %s' % (S, SUB))
    w('button cx=420 cy=118 w=190 h=58 label="GENERATE" key=%s_generate' % s)
    w('button cx=622 cy=118 w=190 h=58 label="MUTATE" key=%s_mutate' % s)
    w('enum_h cx=895 cy=118 label="" key=%s_dir sw=104 sh=58' % s)
    w('popup cx=1170 cy=118 w=170 h=58 label="" key=%s_auto_gen' % s)
    w('#@text cx=1170 cy=160 label="REGEN" size=18 color=sub')
    w('#@frame x=20 y=166 w=1240 h=262 title="MUSTER"')
    for x, (lab, k) in zip(KX, [("DENSITY", "density"), ("ACCENT", "accent"), ("SLIDE", "slide"), ("HOLD", "hold"),
                                 ("VEL RAND", "velrand"), ("OCTAVES", "octaves")]):
        w('knob cx=%d cy=252 r=46 label="%s" key=%s_%s' % (x, lab, s, k))
    w('#@frame x=20 y=440 w=1240 h=264 title="TON + ZEIT"')
    last = ("OFFSET", "a_offset") if s == "a" else ("B TUNE", "b_tune")
    for x, (lab, k) in zip(KX, [("SHIFT", s + "_shift"), ("ALGO " + S, s + "_algo"), ("LENGTH", s + "_length"),
                                 ("GATE", s + "_gate"), last, ("MIDI CH", s + "_channel")]):
        w('knob cx=%d cy=528 r=46 label="%s" key=%s' % (x, lab, k))
    keys = ["density", "accent", "slide", "octaves", "algo", "length", "gate", "offset" if s == "a" else "tune", "hold",
            "shift", "velrand"]
    ql = ",".join(("b_tune" if k == "tune" else "%s_%s" % (s, k)) for k in keys)
    w('qlinks "SEQ %s" = %s,%s_channel,%s_auto_gen,%s_dir' % (S, ql, s, s, s))


def edit(s):
    S = s.upper()
    w("")
    w("[tab EDIT %s]" % S)
    w('#@title text="EDIT %s" %s' % (S, SUB))
    w('enum_h cx=520 cy=118 label="" key=%s_edit_bar sw=180 sh=56' % s)
    w('button cx=930 cy=118 w=190 h=58 label="GENERATE" key=%s_generate' % s)
    w('button cx=1140 cy=118 w=190 h=58 label="MUTATE" key=%s_mutate' % s)
    w('#@frame x=20 y=156 w=1240 h=552 title=""')
    files = ",".join("images/run_%d.png" % i for i in range(17))
    w('picture x=116 y=170 w=1088 h=8 key=%s_run files="%s"' % (s, files))
    for y, lab in ((222, "ON"), (398, "NOTE"), (590, "ACC"), (640, "SLIDE"), (690, "LOCK")):
        w('#@text cx=34 cy=%d label="%s" size=20 align=left color=sub' % (y, lab))
    for c in range(16):   # step numbers within the bar; STEPS 1-16 / 17-32 above says which bar
        w('#@text cx=%d cy=194 label="%d" size=22 color=sub' % (150 + 68 * c, c + 1))
    for c in range(16):
        x = 150 + 68 * c
        w('toggle cx=%d cy=222 w=60 h=40 label="" bw=64 ns=0 key=%s_e%d_gate' % (x, s, c))
        w('slider_v cx=%d cy=398 w=52 h=270 label="" key=%s_e%d_note bw=64 ns=0 strip=images/note_strip.png frames=43' % (x, s, c))
        w('toggle cx=%d cy=590 w=60 h=40 label="" bw=64 ns=0 key=%s_e%d_acc' % (x, s, c))
        w('toggle cx=%d cy=640 w=60 h=40 label="" bw=64 ns=0 key=%s_e%d_sld' % (x, s, c))
        w('toggle cx=%d cy=690 w=60 h=40 label="" bw=64 ns=0 key=%s_e%d_lock' % (x, s, c))
    w('qlinks "EDIT %s" = %s' % (S, ",".join("%s_e%d_note" % (s, c) for c in range(16))))


def mod():
    w("")
    w("[tab MOD]")
    w('#@title text="MOD" %s' % SUB)
    for n, x0 in ((1, 20), (2, 650)):
        cx = x0 + 305
        w('#@frame x=%d y=156 w=610 h=552 title="LFO %d"' % (x0, n))
        w('enum_h cx=%d cy=222 label="" key=lfo%d_shape sw=110 sh=58' % (cx, n))
        w('knob cx=%d cy=318 r=34 label="RATE" key=lfo%d_rate when=lfo%d_sync:off' % (x0 + 110, n, n))
        w('popup cx=%d cy=330 w=170 h=60 label="" key=lfo%d_div when=lfo%d_sync:on' % (x0 + 110, n, n))
        w('knob cx=%d cy=318 r=34 label="AMOUNT 1" key=lfo%d_a1' % (x0 + 305, n))
        w('knob cx=%d cy=318 r=34 label="AMOUNT 2" key=lfo%d_a2' % (x0 + 500, n))
        for j, cx in ((1, x0 + 160), (2, x0 + 450)):
            w('#@text cx=%d cy=478 label="ZIEL %d" size=20 color=sub' % (cx, j))
            w('popup cx=%d cy=522 w=270 h=60 label="" key=lfo%d_d%d' % (cx, n, j))
        w('#@text cx=%d cy=598 label="SYNC" size=20 color=sub' % (x0 + 305))
        w('enum_h cx=%d cy=644 label="" key=lfo%d_sync sw=110 sh=58' % (x0 + 305, n))
    w('qlinks "MOD" = lfo1_shape,lfo1_rate,lfo1_div,lfo1_d1,lfo1_a1,lfo1_d2,lfo1_a2,lfo2_shape,lfo2_rate,lfo2_div,'
      'lfo2_d1,lfo2_a1,lfo2_d2,lfo2_a2')


def glob():
    w("")
    w("[tab GLOBAL]")
    w('#@title text="GLOBAL" %s' % SUB)
    w('#@frame x=20 y=156 w=1240 h=270 title="TONART + TIMING"')
    for cx, cy, wd, key, lab in ((150, 228, 240, "scale", "SCALE"), (150, 350, 240, "root", "ROOT"),
                                 (410, 228, 220, "reset_bars", "RESET ALL"), (410, 350, 220, "blend_mode", "BLEND MODE")):
        w('popup cx=%d cy=%d w=%d h=60 label="" key=%s' % (cx, cy, wd, key))
        w('#@text cx=%d cy=%d label="%s" size=20 color=sub' % (cx, cy + 44, lab))
    for cx, lab, key in ((632, "SWING", "swing"), (812, "JITTER", "jitter"), (992, "BLEND A>B", "blend"),
                         (1172, "CTRL CH", "cc_ch")):
        w('knob cx=%d cy=252 r=42 label="%s" key=%s' % (cx, lab, key))
    w('#@frame x=20 y=438 w=1240 h=270 title="PRESET + CLIP"')
    w('button cx=120 cy=514 w=180 h=76 label="LOAD" key=load')
    w('knob cx=300 cy=506 r=36 label="PRESET" key=slot')
    w('button cx=480 cy=514 w=180 h=76 label="SAVE" key=save')
    w('button cx=740 cy=514 w=240 h=76 label="TO CLIP" key=to_clip')
    w('popup cx=990 cy=514 w=200 h=64 label="" key=clip_bars')
    w('#@text cx=990 cy=560 label="CLIP LEN" size=20 color=sub')
    w('#@text cx=1170 cy=478 label="MUTE" size=20 color=sub')
    w('enum_h cx=1170 cy=520 label="" key=mute sw=78 sh=56')
    w('#@text cx=40 cy=636 label="CV MODE" size=20 align=left color=sub')
    w('enum_h cx=270 cy=640 label="" key=cv_mode sw=78 sh=52')
    w('readout cx=830 cy=640 w=760 h=52 label="" key=clip_status tsize=26 tcolor=fff6cc')
    w('qlinks "GLOBAL" = scale,root,reset_bars,swing,jitter,blend_mode,blend,slot,cc_ch,clip_bars')


seq("a")
edit("a")
seq("b")
edit("b")
mod()
glob()
print("\n".join(out))
