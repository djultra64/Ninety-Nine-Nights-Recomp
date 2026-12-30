"""Experimental transformation of a locally supplied N3 options resource.

The Xenos mount prepares Options and Video using the original menu layers.
The host handles navigation and settings. This module never patches the input
files, and the Video page starts hidden while its controls are unbound.
"""

from __future__ import annotations

import os
import re
import shutil
from collections import Counter
from pathlib import Path

try:
    from .ui_resource import Resource, Token, decode, encode
except ImportError:
    from ui_resource import Resource, Token, decode, encode


BUTTON_ID = 0x03901008
IMAGE_ID = 0x03905009
VALUE_ID = 0x03904008
LABEL_TEXT_ID = 1945
VALUE_TEXT_ID = 1946
AA_BUTTON_ID = 0x03901009
AA_IMAGE_ID = 0x0390500A
AA_VALUE_ID = 0x03904009
AA_LABEL_TEXT_ID = 1947
AA_VALUE_TEXT_ID = 1948
MODE_BUTTON_ID = 0x0390100A
MODE_IMAGE_ID = 0x0390500B
MODE_VALUE_ID = 0x0390400A
MODE_LABEL_TEXT_ID = 1949
MODE_VALUE_TEXT_ID = 1950
LANGUAGE_LABEL_TEXT_ID = 1951
LANGUAGE_VALUE_TEXT_ID = 1952
VIDEO_TEXT_ID = 1953
VSYNC_LABEL_TEXT_ID = 1954
VSYNC_VALUE_TEXT_ID = 1955
ANISOTROPIC_LABEL_TEXT_ID = 1956
ANISOTROPIC_VALUE_TEXT_ID = 1957
DRAW_DISTANCE_LABEL_TEXT_ID = 1958
DRAW_DISTANCE_VALUE_TEXT_ID = 1959

_PREPARED_VIDEO_ROWS = (
    (b"Resolution", (IMAGE_ID, BUTTON_ID, VALUE_ID)),
    (b"AntiAliasing", (AA_IMAGE_ID, AA_BUTTON_ID, AA_VALUE_ID)),
    (b"DisplayMode", (MODE_IMAGE_ID, MODE_BUTTON_ID, MODE_VALUE_ID)),
)
_NEW_PAGE_ROWS = (
    (b"Language", (0x0390500C, 0x0390100B, 0x0390400B), 516, LANGUAGE_LABEL_TEXT_ID),
    (b"Video", (0x0390500D, 0x0390100C), 554, VIDEO_TEXT_ID),
)
_NEW_VIDEO_ROWS = (
    (b"VSync", (0x0390500E, 0x0390100D, 0x0390400C), 254, VSYNC_LABEL_TEXT_ID),
    (b"Anisotropic", (0x0390500F, 0x0390100E, 0x0390400D), 298, ANISOTROPIC_LABEL_TEXT_ID),
    (b"DrawDistance", (0x03905010, 0x0390100F, 0x0390400E), 342, DRAW_DISTANCE_LABEL_TEXT_ID),
)
_ROW_PARTS = (
    (b"IMAGE", b"IM_Option", b"", 430, 0),
    (b"BUTTON", b"BT_Option", b"", 458, 4),
    (b"TEXT", b"TT_Option", b"Value", 925, 4),
)
_VIDEO_BAND_IDS = (0x0380500B, 0x0380500C, 0x03804006)
_HIDDEN_ATTRIBUTE = 18

# The picture under the contrast row; the new rows need its space.
_CONTRAST_EXAMPLE_ID = 0x03905007
# Three rows below contrast need room: vibration moves up this much, then
# contrast, each as a whole across both columns.
_VIBRATION_IDS = (0x03905006, 0x03901006, 0x03906006,
                  0x03805005, 0x03805006, 0x03804003)
_CONTRAST_IDS = (0x03905008, 0x03901007, 0x03906007,
                 0x03805009, 0x0380500A, 0x03804005)
_VIBRATION_RISE = 12
_CONTRAST_RISE = 10
# Background of each video row; its button and value sit 4 px lower.
_VIDEO_ROW_Y = {
    (IMAGE_ID, BUTTON_ID, VALUE_ID): 426,
    (AA_IMAGE_ID, AA_BUTTON_ID, AA_VALUE_ID): 464,
}
_MODE_ROW_Y = 502
_CONTRAST_EXAMPLE_Y = 540
_RESOLUTION_LABELS = {
    "ENG": "Resolution",
    "FRA": "Résolution",
    "GER": "Auflösung",
    "ITA": "Risoluzione",
    "SPA": "Resolución",
}

# Proposed local positions, not certified until checked in the running game.
_MOVED_Y = {
    0x03905002: 160, 0x03905003: 198, 0x03905004: 252,
    0x03905005: 290, 0x03905006: 342, 0x03905008: 398,
    0x03905007: 520,
    0x03901002: 164, 0x03901003: 202, 0x03901004: 256,
    0x03901005: 294, 0x03901006: 348, 0x03901007: 402,
    0x03906002: 164, 0x03906003: 202, 0x03906004: 256,
    0x03906005: 294, 0x03906006: 348, 0x03906007: 402,
    0x03805003: 244, 0x03805004: 244, 0x03804002: 256,
    0x03805005: 336, 0x03805006: 336, 0x03804003: 348,
    0x03805009: 390, 0x0380500A: 390, 0x03804005: 402,
}


def _value(token: Token):
    return token.value


def _matching_brace(tokens: list[Token], opening: int) -> int:
    if tokens[opening].kind != 2 or _value(tokens[opening]) != b"{":
        raise ValueError("expected opening brace")
    depth = 0
    for i in range(opening, len(tokens)):
        value = _value(tokens[i])
        if tokens[i].kind == 2 and value == b"{":
            depth += 1
        elif tokens[i].kind == 2 and value == b"}":
            depth -= 1
            if depth == 0:
                return i
    raise ValueError("unclosed block")


def _node(tokens: list[Token], kind: bytes, name: bytes) -> tuple[int, int]:
    matches = []
    for i in range(len(tokens) - 4):
        if (tokens[i].value == kind and tokens[i + 1].value == b"("
                and tokens[i + 2].value == name and tokens[i + 3].value == b")"
                and tokens[i + 4].value == b"{"):
            matches.append((i, _matching_brace(tokens, i + 4)))
    if len(matches) != 1:
        raise ValueError(f"missing or ambiguous anchor {name!r}")
    return matches[0]


def _property_indices(tokens: list[Token], key: bytes) -> list[int]:
    return [i + 2 for i in range(len(tokens) - 2)
            if tokens[i].value == key and tokens[i + 1].value == b"="
            and tokens[i + 2].kind == 5]


def _set_property(tokens: list[Token], key: bytes, value: int) -> None:
    matches = _property_indices(tokens, key)
    if len(matches) != 1:
        raise ValueError(f"missing or ambiguous property {key!r}")
    i = matches[0]
    tokens[i] = tokens[i]._replace(value=value)


def _clone_node(tokens: list[Token], kind: bytes, name: bytes, new_name: bytes,
                class_id: int, text_id: int | None = None) -> list[Token]:
    start, end = _node(tokens, kind, name)
    clone = tokens[start:end + 1]
    clone[2] = clone[2]._replace(value=new_name)
    _set_property(clone, b"CLASSID", class_id)
    if text_id is not None:
        _set_property(clone, b"TEXTID", text_id)
    return clone


def _items(tokens: list[Token]) -> list[tuple[int, int, int, int]]:
    # ADDITEM = CLASSID ( id ) , POS ( x , y )
    template = (b"ADDITEM", b"=", b"CLASSID", b"(", None, b")", b",",
                b"POS", b"(", None, b",", None, b")")
    found = []
    for i in range(len(tokens) - len(template) + 1):
        candidate = tokens[i:i + len(template)]
        if all(expected is None or t.value == expected
               for t, expected in zip(candidate, template)):
            if any(candidate[j].kind != 5 for j in (4, 9, 11)):
                raise ValueError("invalid numeric attachment")
            found.append((i, candidate[4].value, candidate[9].value, candidate[11].value))
    return found


def _clone_item(tokens: list[Token], source_id: int, new_id: int, x: int, y: int) -> list[Token]:
    matches = [i for i, identifier, _, _ in _items(tokens) if identifier == source_id]
    if len(matches) != 1:
        raise ValueError(f"missing or ambiguous attachment anchor {source_id:#x}")
    result = tokens[matches[0]:matches[0] + 13]
    result[4] = result[4]._replace(value=new_id)
    result[9] = result[9]._replace(value=x)
    result[11] = result[11]._replace(value=y)
    return result


def _require_unused_classes(tokens: list[Token], classes: tuple[int, ...]) -> None:
    """Refuse a resource that already names one of these class IDs anywhere.

    An attachment of an undeclared class would become a second control with the
    same ID once the class is declared, so any number equal to one counts.
    """
    if any(token.kind == 5 and token.value in classes for token in tokens):
        raise ValueError("candidate class ID already exists")


def add_resolution_entry(resource: Resource) -> Resource:
    """Return a modified candidate resource, keeping the input immutable."""
    tokens = list(resource.tokens)
    _require_unused_classes(tokens, (BUTTON_ID, IMAGE_ID, VALUE_ID))

    new_bg = _clone_node(tokens, b"IMAGE", b"IM_OptionBGM", b"IM_OptionResolution",
                         IMAGE_ID)
    new_button = _clone_node(tokens, b"BUTTON", b"BT_OptionBGM", b"BT_OptionResolution",
                             BUTTON_ID, LABEL_TEXT_ID)
    _set_property(new_button, b"SIZE", 445)
    new_value = _clone_node(tokens, b"TEXT", b"TT_OptionVol", b"TT_OptionResolutionValue",
                            VALUE_ID, VALUE_TEXT_ID)
    bg_item = _clone_item(tokens, 0x03905001, IMAGE_ID, 430, 452)
    button_item = _clone_item(tokens, 0x03901001, BUTTON_ID, 458, 456)
    value_item = _clone_item(tokens, 0x03901001, VALUE_ID, 925, 456)

    for index, identifier, _, _ in _items(tokens):
        if identifier in _MOVED_Y:
            tokens[index + 11] = tokens[index + 11]._replace(value=_MOVED_Y[identifier])

    _attach(tokens, bg_item + button_item + value_item)

    # Original control definitions follow their layer's ATTACH block. Insert
    # new declarations immediately after it, before the original definitions.
    _, layer_end = _node(tokens, b"LAYER", b"SN_Option2")
    tokens[layer_end + 1:layer_end + 1] = new_bg + new_button + new_value
    return Resource(tuple(tokens), resource.sources)


def _attachment_block(tokens: list[Token], layer: bytes) -> tuple[int, int]:
    """Return the bounds of the contents of a layer's ATTACH block."""
    start, end = _node(tokens, b"LAYER", layer)
    attachments = [i for i in range(start, end)
                   if tokens[i].value == b"ATTACH" and tokens[i + 1].value == b"{"]
    if len(attachments) != 1:
        raise ValueError(f"missing or ambiguous attachment anchor in {layer!r}")
    opening = attachments[0] + 1
    return opening + 1, _matching_brace(tokens, opening)


def _attach(tokens: list[Token], items: list[Token], layer: bytes = b"SN_Option2") -> None:
    _, insert = _attachment_block(tokens, layer)
    tokens[insert:insert] = items


def add_anti_aliasing_entry(resource: Resource) -> Resource:
    """Add the anti-aliasing row below the one add_resolution_entry added."""
    tokens = list(resource.tokens)
    _require_unused_classes(tokens, (AA_BUTTON_ID, AA_IMAGE_ID, AA_VALUE_ID))
    for i in range(len(tokens) - 2):
        if (tokens[i].value == b"TEXTID" and tokens[i + 1].value == b"="
                and tokens[i + 2].value in (AA_LABEL_TEXT_ID, AA_VALUE_TEXT_ID)):
            raise ValueError("candidate text ID already exists")

    new_bg = _clone_node(tokens, b"IMAGE", b"IM_OptionResolution", b"IM_OptionAntiAliasing",
                         AA_IMAGE_ID)
    new_button = _clone_node(tokens, b"BUTTON", b"BT_OptionResolution",
                             b"BT_OptionAntiAliasing", AA_BUTTON_ID, AA_LABEL_TEXT_ID)
    new_value = _clone_node(tokens, b"TEXT", b"TT_OptionResolutionValue",
                            b"TT_OptionAntiAliasingValue", AA_VALUE_ID, AA_VALUE_TEXT_ID)
    items = (_clone_item(tokens, IMAGE_ID, AA_IMAGE_ID, 430, 490)
             + _clone_item(tokens, BUTTON_ID, AA_BUTTON_ID, 458, 494)
             + _clone_item(tokens, VALUE_ID, AA_VALUE_ID, 925, 494))

    example = [i for i, identifier, _, _ in _items(tokens) if identifier == _CONTRAST_EXAMPLE_ID]
    if len(example) != 1:
        raise ValueError("missing or ambiguous attachment anchor for the contrast example")
    tokens[example[0] + 11] = tokens[example[0] + 11]._replace(value=536)

    _attach(tokens, items)
    _, value_end = _node(tokens, b"TEXT", b"TT_OptionResolutionValue")
    tokens[value_end + 1:value_end + 1] = new_bg + new_button + new_value
    return Resource(tuple(tokens), resource.sources)


def _attachment(tokens: list[Token], identifier: int) -> tuple[int, int]:
    """Token index and height of the only attachment of a control."""
    matches = [(i, y) for i, found, _, y in _items(tokens) if found == identifier]
    if len(matches) != 1:
        raise ValueError(f"missing or ambiguous attachment anchor {identifier:#x}")
    return matches[0]


def _set_y(tokens: list[Token], identifier: int, y: int) -> None:
    index, _ = _attachment(tokens, identifier)
    tokens[index + 11] = tokens[index + 11]._replace(value=y)


def add_display_mode_entry(resource: Resource) -> Resource:
    """Add the display mode row below the two added before, and make room for it."""
    tokens = list(resource.tokens)
    _require_unused_classes(tokens, (MODE_BUTTON_ID, MODE_IMAGE_ID, MODE_VALUE_ID))
    for i in range(len(tokens) - 2):
        if (tokens[i].value == b"TEXTID" and tokens[i + 1].value == b"="
                and tokens[i + 2].value in (MODE_LABEL_TEXT_ID, MODE_VALUE_TEXT_ID)):
            raise ValueError("candidate text ID already exists")

    new_bg = _clone_node(tokens, b"IMAGE", b"IM_OptionAntiAliasing", b"IM_OptionDisplayMode",
                         MODE_IMAGE_ID)
    new_button = _clone_node(tokens, b"BUTTON", b"BT_OptionAntiAliasing",
                             b"BT_OptionDisplayMode", MODE_BUTTON_ID, MODE_LABEL_TEXT_ID)
    new_value = _clone_node(tokens, b"TEXT", b"TT_OptionAntiAliasingValue",
                            b"TT_OptionDisplayModeValue", MODE_VALUE_ID, MODE_VALUE_TEXT_ID)
    # The longest mode names need a narrower name column and a wider value.
    _set_property(new_button, b"SIZE", 350)
    _set_property(new_value, b"SIZE", 325)
    items = (_clone_item(tokens, AA_IMAGE_ID, MODE_IMAGE_ID, 430, _MODE_ROW_Y)
             + _clone_item(tokens, AA_BUTTON_ID, MODE_BUTTON_ID, 458, _MODE_ROW_Y + 4)
             + _clone_item(tokens, AA_VALUE_ID, MODE_VALUE_ID, 830, _MODE_ROW_Y + 4))

    for identifiers, rise in ((_VIBRATION_IDS, _VIBRATION_RISE),
                              (_CONTRAST_IDS, _CONTRAST_RISE)):
        for identifier in identifiers:
            _set_y(tokens, identifier, _attachment(tokens, identifier)[1] - rise)
    for (image, button, value), y in _VIDEO_ROW_Y.items():
        _set_y(tokens, image, y)
        _set_y(tokens, button, y + 4)
        _set_y(tokens, value, y + 4)
    _set_y(tokens, _CONTRAST_EXAMPLE_ID, _CONTRAST_EXAMPLE_Y)

    _attach(tokens, items)
    _, value_end = _node(tokens, b"TEXT", b"TT_OptionAntiAliasingValue")
    tokens[value_end + 1:value_end + 1] = new_bg + new_button + new_value
    return Resource(tuple(tokens), resource.sources)


def _require_video_page_template(tokens: list[Token], prepared_rows: tuple[int, ...]) -> None:
    layers = (
        (b"SN_Option", (0x00605003, 0x00605001, 0x00605002, 0x00603001, 0x00603002, 0x00605005)),
        (b"SN_Option1", (0x03805001, 0x03805002, 0x03804001, 0x03805003, 0x03805004, 0x03804002,
                         0x03805005, 0x03805006, 0x03804003, 0x03805009, 0x0380500A, 0x03804005)),
        (b"SN_Option2", (*range(0x03905001, 0x03905009), *range(0x03901001, 0x03901008),
                         *range(0x03906001, 0x03906008), *prepared_rows)),
    )
    classes = Counter(tokens[i].value for i in _property_indices(tokens, b"CLASSID"))
    if any(count > 1 for count in classes.values()):
        raise ValueError("duplicate class ID in options resource")

    attachments = Counter(identifier for _, identifier, _, _ in _items(tokens))
    for layer, required in layers:
        start, end = _attachment_block(tokens, layer)
        items = _items(tokens[start:end])
        found = tuple(identifier for _, identifier, _, _ in items)
        if (Counter(found) != Counter(required) or end - start != 13 * len(items)
                or any(attachments[identifier] != 1 for identifier in required)):
            raise ValueError(f"missing or ambiguous attachment anchor in {layer!r}")
        if any(identifier not in classes for identifier in required):
            raise ValueError(f"missing class anchor in {layer!r}")
        if layer == b"SN_Option2" and found[-len(prepared_rows):] != prepared_rows:
            raise ValueError("missing attachment anchor for the three prepared video rows")

    texts = Counter(tokens[i].value for i in _property_indices(tokens, b"TEXTID"))
    if (any(texts[identifier] > 1 for identifier in range(LABEL_TEXT_ID, MODE_VALUE_TEXT_ID + 1))
            or any(texts[identifier] for identifier in range(LANGUAGE_LABEL_TEXT_ID,
                                                            DRAW_DISTANCE_VALUE_TEXT_ID + 1))):
        raise ValueError("candidate text ID already exists")
    if any(texts[identifier] == 0 for identifier in range(LABEL_TEXT_ID, MODE_VALUE_TEXT_ID + 1)):
        raise ValueError("missing text anchor for a prepared video row")


def _new_page_row(tokens: list[Token], name: bytes, ids: tuple[int, ...], y: int,
                  label: int, hidden: bool) -> tuple[list[Token], list[Token]]:
    templates = (AA_IMAGE_ID, AA_BUTTON_ID, AA_VALUE_ID)
    items, nodes = [], []
    for identifier, part, source_id, text_id in zip(ids, _ROW_PARTS, templates, (None, label, label + 1)):
        kind, prefix, suffix, x, offset = part
        node = _clone_node(tokens, kind, prefix + b"AntiAliasing" + suffix,
                           prefix + name + suffix, identifier, text_id)
        if hidden:
            _set_property(node, b"ATTRIBUTE", _HIDDEN_ATTRIBUTE)
        nodes.extend(node)
        items.extend(_clone_item(tokens, source_id, identifier, x, y + offset))
    return items, nodes


def add_video_pages(resource: Resource) -> Resource:
    """Arrange Options and Video, leaving every Video control hidden at load."""
    tokens = list(resource.tokens)
    new_ids = tuple(identifier for _, ids, _, _ in _NEW_PAGE_ROWS + _NEW_VIDEO_ROWS
                    for identifier in ids) + _VIDEO_BAND_IDS
    _require_unused_classes(tokens, new_ids)
    prepared_rows = tuple(identifier for _, ids in _PREPARED_VIDEO_ROWS for identifier in ids)
    _require_video_page_template(tokens, prepared_rows)

    first_page_items, video_items, new_nodes = [], [], []
    for rows, target, hidden in ((_NEW_PAGE_ROWS, first_page_items, False),
                                 (_NEW_VIDEO_ROWS, video_items, True)):
        for name, ids, y, label in rows:
            items, nodes = _new_page_row(tokens, name, ids, y, label, hidden)
            target.extend(items)
            new_nodes.extend(nodes)

    _set_y(tokens, _CONTRAST_EXAMPLE_ID, 432)
    for (name, ids), y in zip(_PREPARED_VIDEO_ROWS, (122, 166, 210)):
        for identifier, (kind, prefix, suffix, _, offset) in zip(ids, _ROW_PARTS):
            _set_y(tokens, identifier, y + offset)
            start, end = _node(tokens, kind, prefix + name + suffix)
            node = tokens[start:end + 1]
            _set_property(node, b"ATTRIBUTE", _HIDDEN_ATTRIBUTE)
            tokens[start:end + 1] = node

    _, end = _attachment_block(tokens, b"SN_Option2")
    # Keep the original ADDITEM sequence, with the page controls before the prepared rows.
    video_start = end - 13 * len(prepared_rows)
    tokens[video_start:end] = first_page_items + tokens[video_start:end] + video_items
    _, layer_end = _node(tokens, b"LAYER", b"SN_Option2")
    tokens[layer_end + 1:layer_end + 1] = new_nodes

    band_items, band_nodes = [], []
    band_templates = (
        (b"IMAGE", b"IM_OptionVol_center", b"IM_OptionVideo_center", 0x03805001, 0, 110, None),
        (b"IMAGE", b"IM_OptionVol_right", b"IM_OptionVideo_right", 0x03805002, 376, 110, None),
        (b"TEXT", b"TT_OptionVol", b"TT_OptionVideo", 0x03804001, 150, 122, VIDEO_TEXT_ID),
    )
    for identifier, template in zip(_VIDEO_BAND_IDS, band_templates):
        kind, old_name, new_name, source_id, x, y, text_id = template
        node = _clone_node(tokens, kind, old_name, new_name, identifier, text_id)
        _set_property(node, b"ATTRIBUTE", _HIDDEN_ATTRIBUTE)
        band_nodes.extend(node)
        band_items.extend(_clone_item(tokens, source_id, identifier, x, y))
    _attach(tokens, band_items, layer=b"SN_Option1")
    _, layer_end = _node(tokens, b"LAYER", b"SN_Option1")
    tokens[layer_end + 1:layer_end + 1] = band_nodes

    start, end = _node(tokens, b"TEXT", b"TT_OptionHelp")
    help_text = tokens[start:end + 1]
    _set_property(help_text, b"TEXTID", 514)
    tokens[start:end + 1] = help_text
    return Resource(tuple(tokens), resource.sources)


def add_resolution_strings(data: bytes, language: str, width: int, height: int) -> bytes:
    """Return a candidate legacy text table without modifying its input."""
    label = _RESOLUTION_LABELS.get(language)
    if label is None:
        raise ValueError("unsupported language")
    if (width, height) not in ((1280, 720), (1920, 1080)):
        raise ValueError("unsupported experimental resolution")
    return _append_resolution_strings(data, label, f"{width} x {height}")


def _append_resolution_strings(data: bytes, label: str, value: str) -> bytes:
    return _append_strings(data, ((LABEL_TEXT_ID, label), (VALUE_TEXT_ID, value)))


def _append_strings(data: bytes, entries: tuple[tuple[int, str], ...]) -> bytes:
    used = "|".join(str(identifier) for identifier, _ in entries)
    if re.search(rf"(?m)^\s*({used})\s+\"".encode("ascii"), data):
        raise ValueError("candidate text ID already exists")
    separator = b"" if not data or data.endswith(b"\n") else b"\r\n"
    additions = "".join(f'{identifier} "{value}"\r\n' for identifier, value in entries)
    return data + separator + additions.encode("cp1252")


_XENOS_RESTART_LABELS = {
    "ENG": "Resolution (restart)",
    "FRA": "Résolution (relance)",
    "GER": "Auflösung (Neustart)",
    "ITA": "Risoluzione (riavvio)",
    "SPA": "Resolución (reinicio)",
}
_XENOS_AA_LABELS = {
    "ENG": "Anti-aliasing (restart)",
    "FRA": "Anticrénelage (relance)",
    "GER": "Kantenglättung (Neustart)",
    "ITA": "Antialiasing (riavvio)",
    "SPA": "Antialiasing (reinicio)",
}
# Name of the display mode row and its fullscreen value. The mode applies at
# once, so unlike the rows above it carries no restart note. The host writes the
# same words, in the same encoding, when the value changes.
_XENOS_MODE_TEXTS = {
    "ENG": ("Display mode", "Fullscreen"),
    "FRA": ("Mode d’affichage", "Plein écran"),
    "GER": ("Anzeigemodus", "Vollbild"),
    "ITA": ("Modalità schermo", "Schermo intero"),
    "SPA": ("Modo de pantalla", "Pantalla completa"),
}


# Localized labels and initial values before the host writes the profile.
_XENOS_PAGE_TEXTS = {
    "ENG": ("Language (restart)", "English", "Video", "On", "Anisotropic filtering"),
    "FRA": ("Langue (relance)", "Français", "Vidéo", "Activé", "Filtrage anisotrope"),
    "GER": ("Sprache (Neustart)", "Deutsch", "Video", "Ein", "Anisotrope Filterung"),
    "ITA": ("Lingua (riavvio)", "Italiano", "Video", "Attivato", "Filtro anisotropico"),
    "SPA": ("Idioma (reinicio)", "Español", "Vídeo", "Activado", "Filtro anisótropo"),
}


_XENOS_DRAW_DISTANCE_LABELS = {
    "ENG": "Draw distance",
    "FRA": "Distance d'affichage",
    "GER": "Sichtweite",
    "ITA": "Distanza visiva",
    "SPA": "Distancia de dibujado",
}


def _add_unchanged(source: Path, target: Path) -> None:
    """Put an unchanged game file in the private root without exposing the original."""
    if os.name != "nt":
        target.symlink_to(source)
        return
    # Windows refuses symlinks without a privilege. A hard link would share the
    # original's data and a junction would let a delete reach it, so copy: the
    # private root then holds nothing that points back.
    shutil.copyfile(source, target)


def _raise(error: OSError) -> None:
    raise error


def _replacements(original: Path) -> dict[Path, bytes]:
    """The six replaced files, built from the game's original ones."""
    menu = Path("data/Menu/uioption.uitb")
    resource = add_anti_aliasing_entry(add_resolution_entry(decode((original / menu).read_bytes())))
    replacements = {menu: encode(add_video_pages(add_display_mode_entry(resource)))}
    for language, label in _XENOS_RESTART_LABELS.items():
        table = Path("data/Text") / language / f"defaulttexttable0000_{language.lower()}.txt"
        mode_label, fullscreen = _XENOS_MODE_TEXTS[language]
        language_label, autonym, video, vsync_on, anisotropic = _XENOS_PAGE_TEXTS[language]
        # The values are shown until the host writes the saved choices.
        replacements[table] = _append_strings((original / table).read_bytes(), (
            (LABEL_TEXT_ID, label), (VALUE_TEXT_ID, "1080p"),
            (AA_LABEL_TEXT_ID, _XENOS_AA_LABELS[language]), (AA_VALUE_TEXT_ID, "Off"),
            (MODE_LABEL_TEXT_ID, mode_label), (MODE_VALUE_TEXT_ID, fullscreen),
            (LANGUAGE_LABEL_TEXT_ID, language_label), (LANGUAGE_VALUE_TEXT_ID, autonym),
            (VIDEO_TEXT_ID, video), (VSYNC_LABEL_TEXT_ID, "VSync"), (VSYNC_VALUE_TEXT_ID, vsync_on),
            (ANISOTROPIC_LABEL_TEXT_ID, anisotropic), (ANISOTROPIC_VALUE_TEXT_ID, "4x"),
            (DRAW_DISTANCE_LABEL_TEXT_ID, _XENOS_DRAW_DISTANCE_LABELS[language]),
            (DRAW_DISTANCE_VALUE_TEXT_ID, "1x")))
    return replacements


def write_replacements(original: Path, destination: Path) -> None:
    """Write only the replaced files, to lay over an already prepared game."""
    replacements = _replacements(original)
    if destination.resolve().is_relative_to(original.resolve()):
        raise ValueError("private game root must be outside the original")
    destination.mkdir()
    for path, data in replacements.items():
        (destination / path).parent.mkdir(parents=True, exist_ok=True)
        (destination / path).write_bytes(data)


def stage_resolution_resources(original: Path, destination: Path) -> None:
    """Build a private game root with six replacements and the unchanged files.

    Unchanged files are symlinks on Linux and independent copies on Windows,
    where the root therefore takes as much disk space as the original.
    """
    replacements = _replacements(original)

    if destination.resolve().is_relative_to(original.resolve()):
        raise ValueError("private game root must be outside the original")
    destination.mkdir()
    # Enter linked directories, and fail rather than mount part of the game.
    # Each pending directory keeps the real paths that led to it.
    output = Path(os.path.realpath(destination))
    chains = {os.fspath(original): (Path(os.path.realpath(original)),)}
    for directory, dirs, files in os.walk(original, followlinks=True, onerror=_raise):
        chain = chains.pop(directory)
        relative = Path(directory).relative_to(original)
        for name in dirs:
            child = os.path.join(directory, name)
            real = Path(os.path.realpath(child))
            # A link back up the tree, or into the output, would be copied forever.
            if (any(seen.is_relative_to(real) for seen in chain)
                    or output.is_relative_to(real) or real.is_relative_to(output)):
                raise ValueError(f"linked directories form a loop: {child}")
            chains[child] = (*chain, real)
            (destination / relative / name).mkdir()
        for name in files:
            path = relative / name
            target = destination / path
            if path in replacements:
                target.write_bytes(replacements[path])
            else:
                _add_unchanged(original / path, target)


if __name__ == "__main__":
    import sys

    if len(sys.argv) != 3:
        raise SystemExit("usage: native_options_resource.py ORIGINAL_GAME NEW_FOLDER")
    write_replacements(Path(sys.argv[1]), Path(sys.argv[2]))
