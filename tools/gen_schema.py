#!/usr/bin/env python3
# 一次性生成 sdl_schema.leno（控件属性单一来源）
# 键来源：SDL3.leno 的 @optkeys（键 + 类型注解）；默认值：各 sdl_*.leno 里 set() 的 opts.get(k, 默认)
import re, os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "build", "leno_module", "LenoSDL3", "lib")
SDL3 = os.path.join(LIB, "SDL3.leno")
src = open(SDL3, encoding="utf-8").read()

FILE_OF = {
    "Button": "sdl_button", "Label": "sdl_label", "Edit": "sdl_edit",
    "CheckBox": "sdl_checkbox", "RadioButton": "sdl_radio", "Toggle": "sdl_toggle",
    "LinkButton": "sdl_linkbutton", "ComboBox": "sdl_combobox", "ListBox": "sdl_listbox",
    "Slider": "sdl_slider", "ProgressBar": "sdl_progress", "SpinBox": "sdl_spinbox",
    "Separator": "sdl_separator", "ImageView": "sdl_imageview", "Canvas": "sdl_canvas",
    "RingProgress": "sdl_ring", "Panel": "sdl_panel", "GroupBox": "sdl_groupbox",
    "Card": "sdl_card", "HBox": "sdl_layout", "VBox": "sdl_layout",
    "AnchorBox": "sdl_layout", "ScrollView": "sdl_scrollview", "TabControl": "sdl_tab",
}

specs = {}
for m in re.finditer(r'@optkeys\(\[(.*?)\]\)\s*\n\s*export func (create\w+)', src, re.S):
    parts = re.findall(r'"([^"]+)"', m.group(1))
    typ = m.group(2)[len("create"):]
    specs[typ] = [(p.split(":")[0], p.split(":")[1] if ":" in p else "") for p in parts]

IDENT_DEF = {
    "ALIGN_LEFT": "0", "ALIGN_CENTER": "1", "ALIGN_RIGHT": "2",
    "TRUNCATE_NONE": "0", "TRUNCATE_ELLIPSIS": "1", "TRUNCATE_SCROLL": "2",
    "SystemCursor.POINTER": "11", "SystemCursor.CROSSHAIR": "3",
    "JUSTIFY_START": "0",
    "Separator.DEFAULT_THICKNESS": "1", "Separator.DEFAULT_ALPHA": "200",
    "MODE_SINGLE": "0",
    "MODE_ASPECT_FIT": "0", "MODE_STRETCH": "1", "MODE_ASPECT_FILL": "2",
    "IMG_ASPECT_FIT": "0",
    "_active": "0",
}

def norm_def(v):
    v = v.strip().rstrip(")")
    if v in IDENT_DEF:
        return IDENT_DEF[v]
    if v.startswith('"'):
        return v[1:-1].replace('\\"', '"')
    m = re.match(r'^(-?\d+)\.0+$', v)
    if m:
        return m.group(1)
    return v

defaults = {}
for typ, f in FILE_OF.items():
    path = os.path.join(LIB, f + ".leno")
    if not os.path.exists(path):
        continue
    txt = open(path, encoding="utf-8").read()
    for m in re.finditer(r'opts\.get\("([A-Za-z_]\w*)",\s*([^()]*?)\)', txt):
        k, v = m.group(1), m.group(2)
        if v.strip().startswith("["):
            continue
        defaults.setdefault((typ, k), norm_def(v))

ANN2KIND = {"bool": "bool", "color": "color", "num": "float", "float": "float",
            "int": "int", "string": "string", "Array": "array"}
KEY_KIND = {
    "align": "int", "truncate": "int", "cursor": "int", "font_style": "int",
    "image_mode": "int", "dir": "int", "active": "int", "selected": "int",
    "decimals": "int", "tab_size": "int", "cols": "int", "justify": "int",
    "mode": "string", "style": "string", "type": "string",
    "items": "array", "tabs": "array", "on": "dict",
}

def kind_of(key, ann):
    if ann in ANN2KIND:
        return ANN2KIND[ann]
    if key in KEY_KIND:
        return KEY_KIND[key]
    if key.endswith("_color") or key in ("color", "bg"):
        return "color"
    return "float"

def scope_of(key):
    if key in ("w", "h"):
        return "size"
    if key in ("items", "tabs"):
        return "data"
    if key == "align":
        return "both"
    if key in ("basis", "grow", "shrink", "expand"):
        return "layout"
    return "widget"

CHOICES_BY_TYPE = {
    ("ListBox", "mode"): (["0", "1"], ["0 单选", "1 多选"]),
    ("RingProgress", "mode"): (["idle", "sweep", "value"], ["idle 静止", "sweep 扫动", "value 进度"]),
}
# 同名键不同类型的枚举：先按类型查，再退回按名字
CHOICES = {
    "align": (["0", "1", "2", "3"], ["0 起始", "1 居中", "2 末尾", "3 撑满"]),
    "truncate": (["0", "1", "2"], ["0 不截断", "1 省略号", "2 滚动"]),
    "style": (["", "primary", "danger", "success", "warning", "dark"],
              ["默认（无样式）", "primary", "danger", "success", "warning", "dark"]),
    "image_mode": (["0", "1", "2"], ["0 完整显示", "1 拉伸填满", "2 覆盖填满"]),
    "image_pos": (["left", "right", "top", "bottom"],
                  ["left 左侧", "right 右侧", "top 上方", "bottom 下方"]),
    "dir": (["0", "1"], ["0 水平", "1 垂直"]),
    "font_style": (["0", "1", "2", "3"], ["0 正常", "1 粗体", "2 斜体", "3 粗 + 斜"]),
    "cursor": (["-1", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11"],
               ["不改（-1）", "默认箭头", "文本 I", "等待", "十字", "进度", "左上右下缩放",
                "右上左下缩放", "水平缩放", "垂直缩放", "移动", "禁止", "手型"]),
}

LABEL = {
    "title": "标题", "w": "宽", "h": "高", "bg": "背景色", "bg_color": "背景色",
    "x": "X", "y": "Y", "text": "文本", "style": "风格", "placeholder": "占位",
    "font_size": "字号", "font_path": "字体文件", "font_style": "字形",
    "text_color": "文字色", "border_color": "边框色", "radius": "圆角",
    "spacing": "间距", "pad_x": "内边距X", "pad_y": "内边距Y", "hover_color": "悬停色",
    "image_path": "图片路径", "image_size": "图标尺寸", "visible": "可见",
    "enabled": "启用", "tip": "悬停提示", "wrap": "自动换行", "align": "对齐",
    "align_box": "对齐基准", "min": "最小值", "max": "最大值", "value": "当前值",
    "step": "步长", "item_h": "行高", "bar_w": "滚动条宽", "tab_h": "页签高",
    "active": "选中页", "active_color": "激活色", "tab_color": "页签底色",
    "underline": "下划线", "closable": "可关闭", "shadow": "阴影", "border": "边框",
    "url": "链接", "subtitle": "副标题", "group": "分组", "max_w": "最大宽",
    "truncate": "截断", "checked": "选中", "on": "开启", "image_mode": "图片模式",
    "alpha": "透明度", "show_text": "显示文字", "show_value": "显示数值",
    "show_arrow": "显示箭头", "bar_auto_hide": "滚动条自动隐藏", "fit_w": "宽度跟随",
    "fit_h": "高度跟随", "sel_color": "选中色", "tab_radius": "页签圆角",
    "border_alpha": "边框透明度", "title_pad": "标题内边距", "image_h": "图片高",
    "title_size": "标题字号", "subtitle_size": "副标题字号", "thickness": "线宽",
    "margin": "边距", "color": "颜色", "cursor": "光标", "hover_shift": "悬停位移",
    "wrap_w": "折行宽", "scroll_always": "常滚动", "left": "左锚", "top": "上锚",
    "right": "右锚", "bottom": "下锚", "centerX": "水平居中", "centerY": "垂直居中",
    "multiline": "多行", "readonly": "只读", "password": "密码", "vertical": "垂直",
    "int_mode": "整数模式", "decimals": "小数位", "items": "选项", "tabs": "页签",
    "accent_color": "强调色", "active_text_color": "激活文字色",
    "anim": "动画", "anim_speed": "动画速度", "arrow_color": "箭头色", "arrow_w": "箭头宽",
    "auto_h": "高度自适应", "auto_indent": "自动缩进", "auto_pairs": "自动配对",
    "background": "绘制背景", "badge": "徽标", "badge_bg": "徽标底色", "badge_color": "徽标色",
    "badge_icon": "徽标图标", "badge_pos": "徽标位置", "badge_size": "徽标字号",
    "bare": "无底色", "bar_color": "标签栏色", "bar_hover_color": "滚动条悬停色",
    "bg_image": "背景图", "bg_radius": "背景圆角", "border_selected_color": "选中边框色",
    "border_w": "边框宽", "bracket_color": "括号着色", "checked_color": "选中色",
    "clickable": "可点击", "clip": "裁剪溢出", "close_color": "关闭色",
    "close_hover_color": "关闭悬停色", "color_swatches": "颜色色块",
    "comment_prefix": "注释前缀", "content_bg": "内容底色", "content_click_through": "内容穿透点击",
    "content_clip": "内容裁剪", "content_h": "内容高", "content_pad": "内容内边距",
    "content_w": "内容宽", "current_line": "当前行高亮", "drag_friction": "拖动摩擦",
    "draw_bg": "绘制背景", "editable": "可编辑", "fill_color": "填充色",
    "focus_border": "聚焦边框", "focus_color": "聚焦色", "focusable": "可聚焦",
    "fold_arrows": "折叠箭头", "friction": "惯性摩擦", "gutter_text_color": "行号文字色",
    "hit_pad_y": "命中扩展", "hover_lift": "悬浮高度", "icon": "图标",
    "icon_gap": "图标间距", "icon_size": "图标尺寸", "image_aspect": "图片比例",
    "image_bg": "图片底色", "image_pad": "图片内边距", "image_path_disabled": "禁用图",
    "image_path_hover": "悬停图", "image_path_pressed": "按下图", "image_pos": "图片位置",
    "image_radius": "图片圆角", "image_tint": "图标着色", "indent_guides": "缩进参考线",
    "justify": "主轴对齐", "line_numbers": "行号", "off_color": "关闭色", "on_color": "开启色",
    "overlay_hover_only": "仅悬停显示", "overlay_path": "遮罩图", "overlay_scale": "遮罩缩放",
    "overlay_size": "遮罩尺寸", "pad": "内边距", "padBottom": "下内边距", "padLeft": "左内边距",
    "padRight": "右内边距", "padTop": "上内边距", "placeholder_always": "占位常显",
    "placeholder_color": "占位色", "popup_h": "弹层高", "pressed_color": "按下色",
    "resizable": "可调窗口", "rotation": "旋转", "scroll_color": "滚动条色",
    "select_bar_color": "选中条色", "select_bar_pad_y": "选中条边距", "select_bar_w": "选中条宽",
    "selected": "选中项", "show_header": "显示页签", "size": "尺寸", "snap": "整行滚动",
    "soft_tabs": "空格缩进", "spin": "旋转速度", "sub_font_size": "副字号",
    "subtitle_color": "副标题色", "sweep_speed": "扫动速度", "tab_fill": "页签填充",
    "tab_icon_size": "页签图标尺寸", "tab_size": "缩进宽", "text_align": "文字对齐",
    "text_offset_y": "文字偏移Y", "thumb_color": "滑块色", "title_bold": "标题加粗",
    "track_color": "轨道色", "unchecked_color": "未选色", "underline_hover": "悬停下划线",
    "upscale": "小图放大", "visited": "已访问", "wordWrap": "自动换行",
    "title_color": "标题色", "mode": "模式", "box": "选框尺寸", "gap": "间距", "image_gap": "图片间距", "image_alpha": "图片透明度",
    "padding": "内边距", "shape": "形状", "box_radius": "选框圆角",
}

EXTRA_KEYS = {
    # Button 的 .ui 键是 style（sdl_ui 再映射成 createButton 的 type）
    "Button": [("style", "string")],
}
EXTRA_DEF2 = {("Label", "align_box"): "true"}   # .ui 里 Label 不写 align_box 时自动按"框内"
NON_UI = {"on_click", "text_fn", "sub_text_fn", "segments", "segment_colors",
          "tab_icons", "badges", "item_images", "smooth", "type"}

EXTRA_DEF = {("Button", "align"): "1"}

TYPES = ["Window"] + [t for t in specs if t in FILE_OF]
specs["Window"] = [("title", "string"), ("w", "num"), ("h", "num"),
                   ("bg", "color"), ("resizable", "bool")]

def q(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'

L = []
L.append("// sdl_schema.leno —— **控件属性单一来源**（★ 2026-12-08）")
L.append("// ----------------------------------------------------------------------------")
L.append("// 为什么要有它：键表/默认值/枚举中文原来在 4 个地方各写一份（框架 set()、")
L.append("//   SDL3 的 @optkeys、sdl_ui 的加载白名单、LenoIDE 设计器的属性表），必然漂移 ⇒")
L.append("//   缺键、默认值写错、面板比手写少、truncate 类型错、align_box 语义漂移……全从这里来 ✗")
L.append("// 现在只维护这一份：.ui 加载（sdl_ui）、设计器属性行/默认值/中文名、文档 都从它派生。")
L.append("//")
L.append("// 键/默认值由 tools/gen_schema.py 从框架源码生成；改默认值先改控件源码再重跑脚本。")
L.append("export struct KeySpec {")
L.append('    string name = ""')
L.append('    string kind = "float"      // float / int / bool / string / color / array / dict')
L.append('    string def = ""            // 未写进 .ui 时的默认值（显示用；颜色由面板按主题解析）')
L.append('    string label = ""          // 属性页中文名')
L.append('    string scope = "widget"    // widget=createXxx / size=w,h / layout=add() / data / meta / both')
L.append("    Array[string] choices = []")
L.append("    Array[string] labels = []")
L.append("}")
L.append("")
L.append("export struct ControlSpec {")
L.append('    string typ = ""')
L.append("    Array[KeySpec] keys = []")
L.append("}")
L.append("")
L.append("func _k(string name, string kind, string def, string label, string scope): KeySpec {")
L.append("    KeySpec s = new KeySpec()")
L.append("    s.name = name; s.kind = kind; s.def = def; s.label = label; s.scope = scope")
L.append("    return s")
L.append("}")
L.append("func _e(string name, string def, string label, string scope, Array[string] ch, Array[string] lbs): KeySpec {")
L.append('    KeySpec s = _k(name, "int", def, label, scope)')
L.append("    s.choices = ch; s.labels = lbs")
L.append("    return s")
L.append("}")
L.append("")
L.append("Array[ControlSpec] _SPECS = [")

for typ in TYPES:
    seen = set()
    rows = []
    merged = list(specs[typ]) + EXTRA_KEYS.get(typ, [])
    if typ != "Window":
        have = set(k for k, _ in merged)
        for k4 in ("x", "y", "w", "h"):
            if k4 not in have:
                merged.append((k4, ""))
    for key, ann in merged:
        if key in seen or key in NON_UI:
            continue
        seen.add(key)
        kind = kind_of(key, ann)
        scope = scope_of(key)
        label = LABEL.get(key, key)
        d = EXTRA_DEF2.get((typ, key), EXTRA_DEF.get((typ, key), defaults.get((typ, key), "")))
        if typ == "Window":
            if key == "resizable":
                d = "true"
            if key == "w":
                d = "800"
            if key == "h":
                d = "600"
        if kind == "color":
            d = ""
        ch, lbs = CHOICES_BY_TYPE.get((typ, key), CHOICES.get(key, ([], [])))
        ch, lbs = ch, lbs
        if ch:
            chs = "[" + ", ".join(q(v) for v in ch) + "]"
            lbs2 = "[" + ", ".join(q(v) for v in lbs) + "]"
            rows.append(f"        _e({q(key)}, {q(d)}, {q(label)}, {q(scope)}, {chs}, {lbs2}),")
        else:
            rows.append(f"        _k({q(key)}, {q(kind)}, {q(d)}, {q(label)}, {q(scope)}),")
    L.append(f"    new ControlSpec(typ = {q(typ)}, keys = [")
    L.extend(rows)
    L.append("    ]),")

L.append("]")
L.append("")
L.append("// ==================== 查询 ====================")
L.append("export func spec_of(string typ): ControlSpec? {")
L.append("    for _SPECS to s { if s.typ == typ { return s } }")
L.append("    return null")
L.append("}")
L.append("export func keys_of(string typ): Array[string] {")
L.append("    Array[string] out = []")
L.append("    for _SPECS to s {")
L.append("        if s.typ != typ { continue }")
L.append("        for s.keys to k { out.add(k.name) }")
L.append("        return out")
L.append("    }")
L.append("    return out")
L.append("}")
L.append("")
L.append("")
L.append("// ---- 按类型查询（.ui 加载 / 属性页都走这些）----")
L.append("export func has_key(string typ, string key): bool {")
L.append("    for _SPECS to s {")
L.append("        if s.typ != typ { continue }")
L.append("        for s.keys to k { if k.name == key { return true } }")
L.append("        return false")
L.append("    }")
L.append("    return false")
L.append("}")
L.append("export func key_scope(string typ, string key): string {")
L.append("    for _SPECS to s {")
L.append("        if s.typ != typ { continue }")
L.append("        for s.keys to k { if k.name == key { return k.scope } }")
L.append("        return \"\"")
L.append("    }")
L.append("    return \"\"")
L.append("}")
L.append("export func key_def(string typ, string key): string {")
L.append("    for _SPECS to s {")
L.append("        if s.typ != typ { continue }")
L.append("        for s.keys to k { if k.name == key { return k.def } }")
L.append("        return \"\"")
L.append("    }")
L.append("    return \"\"")
L.append("}")
L.append("export func typed_kind(string typ, string key): string {")
L.append("    for _SPECS to s {")
L.append("        if s.typ != typ { continue }")
L.append("        for s.keys to k { if k.name == key { return k.kind } }")
L.append("        return \"\"")
L.append("    }")
L.append("    return \"\"")
L.append("}")
L.append("Dict[string, string] _KIND = {}")
L.append("Dict[string, string] _LABEL = {}")
L.append("Dict[string, Array[string]] _CH = {}")
L.append("Dict[string, Array[string]] _LB = {}")
L.append("bool _metaReady = false")
L.append("")
L.append("func _build_meta() {")
L.append("    if _metaReady { return }")
L.append("    _metaReady = true")
L.append("    for _SPECS to s {")
L.append("        for s.keys to k {")
L.append("            if not _KIND.has(k.name) { _KIND.set(k.name, k.kind) }")
L.append('            if not _LABEL.has(k.name) and k.label != "" { _LABEL.set(k.name, k.label) }')
L.append("            if k.choices.len() > 0 and not _CH.has(k.name) { _CH.set(k.name, k.choices); _LB.set(k.name, k.labels) }")
L.append("        }")
L.append("    }")
L.append("}")
L.append("")
L.append("export func key_kind(string k): string {")
L.append("    _build_meta()")
L.append('    return _KIND.get(k, "string")')
L.append("}")
L.append("export func key_label(string k): string {")
L.append("    _build_meta()")
L.append("    return _LABEL.get(k, k)")
L.append("}")
L.append("export func key_choices(string k): Array[string] {")
L.append("    _build_meta()")
L.append("    if _CH.has(k) { return _CH[k] }")
L.append("    return []")
L.append("}")
L.append("export func key_choice_labels(string k): Array[string] {")
L.append("    _build_meta()")
L.append("    if _LB.has(k) { return _LB[k] }")
L.append("    return []")
L.append("}")
L.append("")

open(os.path.join(LIB, "sdl_schema.leno"), "w", encoding="utf-8").write("\n".join(L))
print("written", len("\n".join(L)), "bytes;", len(TYPES), "types")
i = L.index('    new ControlSpec(typ = "CheckBox", keys = [')
print("\n".join(L[i:i + 12]))


# ---- 生成文档：docs/控件属性表.md ----
docs = ["# 控件属性表（由 sdl_schema.leno 自动生成，别手改）", ""]
docs.append("> 生成方式：`tools/gen_schema.py`；键/默认值来自框架源码的 `@optkeys` 与各控件 `set()`。")
docs.append("")
for typ in TYPES:
    keys = [r for r in specs[typ] if r[0] not in NON_UI]
    if not keys:
        continue
    docs.append(f"## {typ}")
    docs.append("")
    docs.append("| 键 | 类型 | 默认值 | 作用域 | 中文名 | 取值 |")
    docs.append("|---|---|---|---|---|---|")
    for key, ann in keys:
        kind = kind_of(key, ann)
        scope = scope_of(key)
        label = LABEL.get(key, key)
        d = defaults.get((typ, key), EXTRA_DEF.get((typ, key), EXTRA_DEF2.get((typ, key), "")))
        if kind == "color":
            d = "（主题色）"
        ch, lbs = CHOICES_BY_TYPE.get((typ, key), CHOICES.get(key, ([], [])))
        chs = " / ".join(lbs) if lbs else ""
        docs.append(f"| `{key}` | {kind} | {d if d != '' else '（空）'} | {scope} | {label} | {chs} |")
    docs.append("")
doc_path = os.path.join(ROOT, "控件属性表.md")
open(doc_path, "w", encoding="utf-8").write("\n".join(docs))
print("docs written:", doc_path)
