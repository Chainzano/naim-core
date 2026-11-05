"""Generated UI fixtures and independent geometry. Never write image files."""
import io
import random

SCENES = ("form", "toolbar", "menu", "tabs", "tree", "table", "dialog",
          "duplicates", "scroll", "canvas")
SCALES = (1, 1.25, 1.5, 2)


def cases():
    for index, scene in enumerate(SCENES):
        for language in ("en", "ru"):
            for dark in (False, True):
                for scale_index, scale in enumerate(SCALES):
                    control = (index + (language == "ru") + dark + scale_index) % 2
                    yield {"id": f"{scene}-{language}-{int(dark)}-{scale}",
                           "scene": scene, "language": language, "dark": dark,
                           "scale": scale, "split": "control" if control else "development"}


def render(case):
    from PIL import Image, ImageDraw, ImageFont

    russian, dark, scale = case["language"] == "ru", case["dark"], case["scale"]
    # Separate fixed layouts for development and control. No truth enters a model prompt.
    rng = random.Random(173 if case["split"] == "control" else 131)
    dx, dy = rng.randrange(0, 15), rng.randrange(0, 12)
    background, ink = ("#17212b", "#eff3fa") if dark else ("#edf0f4", "#17212b")
    surface = "#293949" if dark else "#ffffff"
    image = Image.new("RGB", (round(1000 * scale), round(700 * scale)), background)
    draw = ImageDraw.Draw(image)
    font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", round(19 * scale))
    nodes = []

    def text(x, y, value, color=ink):
        draw.text(((x + dx) * scale, (y + dy) * scale), value, font=font, fill=color)

    def add(role, en, ru, box, *, parent=None, label_for=None, state=None, icon=None):
        label = ru if russian else en
        identifier = f"g{len(nodes) + 1}"
        left, top, right, bottom = box
        translated = [left + dx, top + dy, right + dx, bottom + dy]
        bounds = tuple(round(v * scale) for v in translated)
        disabled = state and state.get("enabled") is False
        fill = "#555b63" if disabled else ("#2767af" if role in ("button", "tab") else surface)
        if role not in ("label", "cell", "list_item", "tree_item", "menu_item"):
            draw.rounded_rectangle(bounds, radius=round(4 * scale), fill=fill,
                                   outline="#8a96a7", width=max(1, round(scale)))
        if icon:
            cx, cy = (left + right) / 2 + dx, (top + bottom) / 2 + dy
            if icon == "search":
                draw.ellipse(((cx-10)*scale, (cy-12)*scale, (cx+7)*scale, (cy+5)*scale), outline=ink, width=round(3*scale))
                draw.line(((cx+5)*scale, (cy+3)*scale, (cx+15)*scale, (cy+13)*scale), fill=ink, width=round(3*scale))
            elif icon == "plus":
                draw.line(((cx-12)*scale, cy*scale, (cx+12)*scale, cy*scale), fill=ink, width=round(3*scale))
                draw.line((cx*scale, (cy-12)*scale, cx*scale, (cy+12)*scale), fill=ink, width=round(3*scale))
            else:
                draw.line(((cx-12)*scale, (cy-12)*scale, (cx+12)*scale, (cy+12)*scale), fill=ink, width=round(3*scale))
                draw.line(((cx+12)*scale, (cy-12)*scale, (cx-12)*scale, (cy+12)*scale), fill=ink, width=round(3*scale))
        else:
            marker = ""
            if role == "checkbox": marker = "[x] " if state and state.get("checked") else "[ ] "
            if role == "radio": marker = "(o) " if state and state.get("selected") else "( ) "
            if role == "tree_item": marker = "v " if state and state.get("expanded") else "> "
            text(left + 8, top + 8, marker + label, "#a6aab0" if disabled else ink)
        nodes.append({"id": identifier, "label": label, "role": role,
                      "box": [translated[0]/1000, translated[1]/700, translated[2]/1000, translated[3]/700],
                      "parentId": parent, "labelForId": label_for, "states": state or {}})
        return identifier

    scene = case["scene"]
    if scene in ("form", "canvas"):
        group = add("group", "Contact details", "Контакты", (25, 35, 925, 555))
        first = add("label", "Name", "Имя", (55, 110, 235, 150), parent=group)
        field = add("edit", "Alex", "Алекс", (265, 105, 825, 155), parent=group, state={"enabled": True, "readOnly": False})
        nodes[-2]["labelForId"] = field
        add("label", "Reference", "Номер", (55, 200, 235, 240), parent=group)
        field = add("edit", "ID 2048", "ID 2048", (265, 195, 825, 245), parent=group, state={"readOnly": True})
        nodes[-2]["labelForId"] = field
        add("checkbox", "Notifications", "Уведомления", (55, 295, 400, 345), parent=group, state={"checked": True})
        add("button", "Save", "Сохранить", (620, 440, 815, 495), parent=group, state={"enabled": True})
        add("button", "Reset", "Сбросить", (365, 440, 555, 495), parent=group, state={"enabled": False})
        subject = "the editable Name field" if not russian else "редактируемое поле Имя"
        wanted = nodes[2]
    elif scene == "toolbar":
        group = add("toolbar", "Tools", "Инструменты", (25, 35, 925, 145))
        wanted_id = add("button", "Search", "Поиск", (60, 85, 110, 135), parent=group, icon="search")
        add("button", "Add", "Добавить", (155, 85, 205, 135), parent=group, icon="plus")
        add("button", "Close", "Закрыть", (250, 85, 300, 135), parent=group, icon="close")
        wanted = next(n for n in nodes if n["id"] == wanted_id)
        subject = "the magnifying-glass Search button"
    elif scene in ("menu", "tree"):
        role, item = ("menu", "menu_item") if scene == "menu" else ("tree", "tree_item")
        group = add(role, "Workspace", "Рабочая область", (35, 35, 435, 565))
        for index, (en, ru) in enumerate((("Projects", "Проекты"), ("Documents", "Документы"), ("Settings", "Настройки"))):
            add(item, en, ru, (75, 140 + index*100, 405, 195 + index*100), parent=group,
                state={"expanded": index == 0} if scene == "tree" else {})
        wanted, subject = nodes[-1], "the Settings item in the Workspace"
    elif scene == "tabs":
        for index, (en, ru) in enumerate((("Overview", "Обзор"), ("History", "История"), ("Settings", "Настройки"))):
            add("tab", en, ru, (35+index*275, 45, 280+index*275, 105), state={"selected": index == 1})
        add("document", "History entries", "Записи истории", (35, 155, 920, 565))
        wanted, subject = nodes[1], "the selected History tab"
    elif scene == "table":
        group = add("table", "Files", "Файлы", (35, 35, 925, 550))
        for row, (en, ru) in enumerate((("Name", "Имя"), ("Report", "Отчёт"), ("Draft", "Черновик"))):
            add("cell", en, ru, (65, 105+row*100, 410, 155+row*100), parent=group)
            add("cell", str(20+row), str(20+row), (485, 105+row*100, 850, 155+row*100), parent=group)
        wanted, subject = nodes[3], "the Report cell in the Files table"
    elif scene == "dialog":
        add("document", "Background page", "Фоновая страница", (25, 30, 940, 630))
        group = add("dialog", "Save changes?", "Сохранить изменения?", (200, 170, 790, 490))
        add("button", "Cancel", "Отмена", (255, 380, 465, 445), parent=group)
        add("button", "Save", "Сохранить", (515, 380, 730, 445), parent=group)
        wanted, subject = nodes[-1], "the Save button in the open dialog"
    elif scene == "duplicates":
        for index, (en, ru) in enumerate((("Profile", "Профиль"), ("Network", "Сеть"))):
            left = 35 + 465*index
            group = add("group", en, ru, (left, 45, left+430, 465))
            add("button", "Save", "Сохранить", (left+65, 345, left+350, 410), parent=group)
        wanted, subject = nodes[-1], "the Save button inside the Network group"
    else:
        group = add("list", "Tasks", "Задачи", (35, 40, 925, 590))
        for index, (en, ru) in enumerate((("Prepare", "Подготовить"), ("Review", "Проверить"), ("Publish", "Опубликовать"))):
            add("list_item", en, ru, (75, 145+index*100, 790, 205+index*100), parent=group, state={"selected": index == 1})
        add("scroll_area", "Scroll", "Прокрутка", (855, 125, 900, 555))
        wanted, subject = nodes[2], "the selected Review task"
    out = io.BytesIO()
    image.save(out, format="PNG")
    image.close()
    return out.getvalue(), nodes, wanted, subject


def iou(a, b):
    intersection = max(0, min(a[2], b[2])-max(a[0], b[0])) * max(0, min(a[3], b[3])-max(a[1], b[1]))
    union = (a[2]-a[0])*(a[3]-a[1]) + (b[2]-b[0])*(b[3]-b[1]) - intersection
    return intersection / union if union else 0


def score_structure(truth, predicted):
    # Geometry-only matching prevents a correct label from concealing a wrong box.
    matches, used = {}, set()
    pairs = sorted(((iou(a["box"], b["box"]), a["id"], b["id"])
                    for a in truth for b in predicted), reverse=True)
    for overlap, actual, found in pairs:
        if overlap >= 0.5 and actual not in matches and found not in used:
            matches[actual] = found
            used.add(found)
    actuals, founds = {n["id"]: n for n in truth}, {n["id"]: n for n in predicted}
    role_correct = sum(actuals[a]["role"] == founds[b]["role"] for a, b in matches.items())
    relation_total = relation_correct = state_total = state_correct = 0
    for actual in truth:
        found = founds.get(matches.get(actual["id"]))
        for key in ("parentId", "labelForId"):
            if actual[key] is not None:
                relation_total += 1
                relation_correct += bool(found and actual[key] in matches and found[key] == matches[actual[key]])
        for key, expected in actual["states"].items():
            state_total += 1
            state_correct += bool(found and found["states"].get(key) is expected)
    return {"truth": len(truth), "predicted": len(predicted), "matched": len(matches),
            "roleCorrect": role_correct, "relationTotal": relation_total,
            "relationCorrect": relation_correct, "stateTotal": state_total, "stateCorrect": state_correct}
