import os
import shutil
import stat
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ui_resource as ui

try:
    import native_options_resource as options
except ModuleNotFoundError:
    options = None


def text(value, kind=3):
    return ui.Token(kind, value.encode("ascii"), 1, 0)


def punctuation(value):
    return text(value, 2)


def number(value):
    return ui.Token(5, value, 1, 0)


def node(kind, name, body):
    return [text(kind), punctuation("("), text(name, 4), punctuation(")"),
            punctuation("{"), *body, punctuation("}")]


def prop(name, value):
    return [text(name), punctuation("="), number(value)]


def size(width, height):
    return [*prop("SIZE", width), punctuation(","), number(height)]


def item(identifier, x, y):
    return [text("ADDITEM"), punctuation("="), text("CLASSID"), punctuation("("),
            number(identifier), punctuation(")"), punctuation(","), text("POS"),
            punctuation("("), number(x), punctuation(","), number(y), punctuation(")")]


def fixture(*attached):
    names = ("BGM", "SE", "Voice", "CamY", "CamX", "Vib", "Contrast")
    bg_ids = (0x03905001, 0x03905002, 0x03905003, 0x03905004,
              0x03905005, 0x03905006, 0x03905008)
    button_ids = tuple(range(0x03901001, 0x03901008))
    slider_ids = tuple(range(0x03906001, 0x03906008))
    main = [
        text("ATTACH"), punctuation("{"),
        *(token for identifier, y in zip(bg_ids, (122, 166, 210, 290, 334, 400, 480))
          for token in item(identifier, 430, y)),
        *(token for identifier, x, y in zip(button_ids, (458, 460, 458, 461, 463, 462, 462),
                                           (126, 170, 214, 294, 338, 406, 486))
          for token in item(identifier, x, y)),
        *(token for identifier, x, y in zip(slider_ids[:6], (840, 840, 840, 880, 880, 880),
                                           (126, 171, 215, 294, 338, 404))
          for token in item(identifier, x, y)),
        *item(0x03905007, 460, 530), *item(0x03906007, 840, 486), *attached,
        punctuation("}")]
    for name, bg, button, slider, label in zip(names, bg_ids, button_ids, slider_ids,
                                               (7, 8, 9, 88, 89, 6, 103)):
        slider_size = (240, 30) if name in ("CamY", "CamX", "Vib") else (280, 28)
        main += control("IMAGE", "IM_Option" + name, bg, (738, 38), 19)
        main += control("BUTTON", "BT_Option" + name, button, (300, 30), 3, label)
        main += control("SLIDER", "SD_Option" + name, slider, slider_size, 3)
    uv = [*prop("UV", 0), punctuation(","), number(0), punctuation(","), number(680),
          punctuation(","), number(80)]
    main += control("IMAGE", "IM_Contrast_EX", 0x03905007, (680, 70), 19, extra=uv)
    main = node("LAYER", "SN_Option2", [*prop("CLASSID", 0x03900000), *main])

    bands = (("Vol", 1, 1, 110, 106), ("Cam", 3, 2, 275, 107),
             ("Vib", 5, 3, 390, 6), ("Contrast", 9, 5, 470, 103))
    band_items, band_controls = [], []
    for name, image, caption, y, label in bands:
        center, right, title = 0x03805000 + image, 0x03805001 + image, 0x03804000 + caption
        band_items += item(center, 0, y) + item(right, 376, y) + item(title, 150, y + 12)
        band_controls += control("IMAGE", "IM_Option" + name + "_center", center, (376, 56), 19)
        band_controls += control("IMAGE", "IM_Option" + name + "_right", right, (40, 56), 19)
        band_controls += control("TEXT", "TT_Option" + name, title, (200, 34), 19, label)
    left = node("LAYER", "SN_Option1", [
        *prop("CLASSID", 0x03800000), text("ATTACH"), punctuation("{"), *band_items,
        punctuation("}"), *band_controls])

    frame_controls = (
        ("IMAGE", "IM_Option_BG", 0x00605003, (1280, 520), 19, None, (0, 100)),
        ("IMAGE", "IM_Option_Underline", 0x00605001, (1280, 16), 19, None, (0, 90)),
        ("IMAGE", "IM_Option_Headline", 0x00605002, (1024, 64), 19, None, (128, 32)),
        ("TEXT", "TT_Option", 0x00603001, (400, 40), 18, None, (60, 40)),
        ("TEXT", "TT_OptionHelp", 0x00603002, (920, 30), 19, 513, (260, 630)),
        ("IMAGE", "IM_Option_Underline_down", 0x00605005, (1280, 16), 19, None, (0, 612)),
    )
    frame = [
        *prop("CLASSID", 0x00600000), text("ATTACH"), punctuation("{"),
        *(token for _, _, identifier, _, _, _, xy in frame_controls
          for token in item(identifier, *xy)),
        punctuation("}")]
    for kind, name, identifier, dimensions, attribute, label, _ in frame_controls:
        frame += control(kind, name, identifier, dimensions, attribute, label)
    frame = node("LAYER", "SN_Option", frame)

    return ui.Resource(tuple(main + left + frame), (b"Menu\\Test.uit",))


def control(kind, name, identifier, dimensions, attribute, label=None, extra=()):
    caption = prop("TEXTID", label) if label is not None else []
    return node(kind, name, [*prop("CLASSID", identifier), *size(*dimensions),
                            *prop("ATTRIBUTE", attribute), *caption, *extra])


# Top of the footer line in the original options screen.
FOOTER_Y = 612
AA_LABELS = {
    "ENG": "Anti-aliasing (restart)",
    "FRA": "Anticrénelage (relance)",
    "GER": "Kantenglättung (Neustart)",
    "ITA": "Antialiasing (riavvio)",
    "SPA": "Antialiasing (reinicio)",
}


def video_rows(resource):
    return options.add_anti_aliasing_entry(options.add_resolution_entry(resource))


def three_rows(resource):
    return options.add_display_mode_entry(video_rows(resource))


# Name, value shown at boot and the other value, in the game's five languages.
MODE_TEXTS = {
    "ENG": ("Display mode", "Fullscreen"),
    "FRA": ("Mode d\u2019affichage", "Plein \u00e9cran"),
    "GER": ("Anzeigemodus", "Vollbild"),
    "ITA": ("Modalit\u00e0 schermo", "Schermo intero"),
    "SPA": ("Modo de pantalla", "Pantalla completa"),
}


def positions(resource):
    return {identifier: (x, y) for _, identifier, x, y in options._items(list(resource.tokens))}


def attached_to_options(resource, layer=b"SN_Option2"):
    """Class IDs the options layer attaches, in order."""
    tokens = list(resource.tokens)
    start, end = options._node(tokens, b"LAYER", layer)
    return [identifier for _, identifier, _, _ in options._items(tokens[start:end + 1])]


def declarations(resource):
    """Name, class ID, text ID and size of each declared control, in file order."""
    tokens = list(resource.tokens)
    found = []
    for i in range(len(tokens) - 4):
        if (tokens[i].value in (b"IMAGE", b"BUTTON", b"TEXT", b"SLIDER") and tokens[i + 1].value == b"("
                and tokens[i + 3].value == b")" and tokens[i + 4].value == b"{"):
            body = [t.value for t in tokens[i:options._matching_brace(tokens, i + 4) + 1]]
            at = {key: body.index(key) + 2 for key in (b"CLASSID", b"TEXTID", b"SIZE")
                  if key in body}
            width = at.get(b"SIZE")
            found.append((tokens[i + 2].value, body[at[b"CLASSID"]],
                          body[at[b"TEXTID"]] if b"TEXTID" in at else None,
                          (body[width], body[width + 2]) if width else None))
    return found


def node_values(resource, kind, name):
    tokens = list(resource.tokens)
    start, end = options._node(tokens, kind, name)
    return [token.value for token in tokens[start:end + 1]]


def property_value(values, name):
    return values[values.index(name) + 2]


def staged_menu():
    with tempfile.TemporaryDirectory() as tmp:
        root = game_fixture(Path(tmp) / "original")
        staged = Path(tmp) / "staged"
        options.stage_resolution_resources(root, staged)
        return ui.decode((staged / "data/Menu/uioption.uitb").read_bytes())


def game_fixture(root):
    """A game root holding only the files the Xenos options mount reads."""
    menu = root / "data/Menu/uioption.uitb"
    menu.parent.mkdir(parents=True)
    menu.write_bytes(ui.encode(fixture()))
    (root / "default.xex").write_bytes(b"private")
    for lang in ("ENG", "FRA", "GER", "ITA", "SPA"):
        table = root / "data/Text" / lang / f"defaulttexttable0000_{lang.lower()}.txt"
        table.parent.mkdir(parents=True)
        table.write_bytes(b'1 "Original"\r\n')
    return root


def link_directory(target, link):
    if os.name == "nt":  # a junction needs no privilege, unlike a symbolic link
        import _winapi

        _winapi.CreateJunction(str(target.resolve()), str(link))
    else:
        link.symlink_to(target.resolve(), target_is_directory=True)


def unlink_directory(link):
    """Remove the link itself, never what it points to."""
    (os.rmdir if os.name == "nt" else os.unlink)(link)


class NativeOptionsResourceTests(unittest.TestCase):
    def setUp(self):
        self.assertIsNotNone(options, "native options transformation must exist")

    def test_adds_resolution_button_without_changing_original(self):
        original = fixture()
        transformed = options.add_resolution_entry(original)
        self.assertEqual(original, fixture())
        self.assertEqual(ui.decode(ui.encode(transformed)), transformed)
        values = [token.value for token in transformed.tokens]
        self.assertIn(b"BT_OptionResolution", values)
        self.assertIn(b"TT_OptionResolutionValue", values)
        self.assertIn(options.BUTTON_ID, values)
        self.assertIn(options.VALUE_ID, values)
        self.assertIn(options.LABEL_TEXT_ID, values)
        self.assertIn(options.VALUE_TEXT_ID, values)

    def test_restart_label_has_room_before_the_value(self):
        tokens = list(options.add_resolution_entry(fixture()).tokens)
        first, last = options._node(tokens, b"BUTTON", b"BT_OptionResolution")
        body = [token.value for token in tokens[first:last + 1]]
        width = body[body.index(b"SIZE") + 2]
        attachments = {identifier: (x, y) for _, identifier, x, y in options._items(tokens)}
        label_x, label_y = attachments[options.BUTTON_ID]
        value_x, value_y = attachments[options.VALUE_ID]
        self.assertGreaterEqual(width, 425)
        self.assertLessEqual(label_x + width, value_x)
        self.assertEqual(label_y, value_y)

    def test_private_mount_replaces_only_options_and_language_tables(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            menu = root / "data/Menu/uioption.uitb"
            original = menu.read_bytes()
            staged = Path(tmp) / "staged"
            self.assertTrue(hasattr(options, "stage_resolution_resources"))
            options.stage_resolution_resources(root, staged)
            self.assertEqual(menu.read_bytes(), original)
            self.assertEqual((staged / "default.xex").read_bytes(), b"private")
            if os.name != "nt":
                self.assertEqual((staged / "default.xex").resolve(), root / "default.xex")
            self.assertIn(b"BT_OptionResolution", [t.value for t in
                          ui.decode((staged / menu.relative_to(root)).read_bytes()).tokens])
            for lang in ("ENG", "FRA", "GER", "ITA", "SPA"):
                table = Path("data/Text") / lang / f"defaulttexttable0000_{lang.lower()}.txt"
                self.assertEqual((root / table).read_bytes(), b'1 "Original"\r\n')
                # The value shown until the host writes the saved choice.
                self.assertIn(b'1946 "1080p"', (staged / table).read_bytes())

    @unittest.skipUnless(os.name == "nt", "Windows mount mechanism")
    def test_windows_mount_cannot_write_through_to_the_original(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            staged = Path(tmp) / "staged"
            options.stage_resolution_resources(root, staged)
            for path in staged.rglob("*"):
                info = os.lstat(path)
                self.assertFalse(info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT,
                                 path)
                if path.is_file():
                    source = root / path.relative_to(staged)
                    # A hard link would be the same file and have two names.
                    self.assertFalse(os.path.samefile(path, source), path)
                    self.assertEqual(info.st_nlink, 1, path)
                    self.assertEqual(os.stat(source).st_nlink, 1, source)
            (staged / "default.xex").write_bytes(b"overwritten")
            shutil.rmtree(staged)
            self.assertEqual((root / "default.xex").read_bytes(), b"private")
            self.assertTrue((root / "data/Menu/uioption.uitb").is_file())

    @unittest.skipUnless(os.name == "nt", "Windows directory junctions")
    def test_windows_mount_copies_what_a_junction_in_the_original_points_to(self):
        import _winapi

        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            movies = Path(tmp) / "movies-elsewhere"
            movies.mkdir()
            (movies / "intro.bik").write_bytes(b"movie")
            _winapi.CreateJunction(str(movies), str(root / "data/Movies"))
            staged = Path(tmp) / "staged"
            options.stage_resolution_resources(root, staged)
            copied = staged / "data/Movies"
            self.assertFalse(os.lstat(copied).st_file_attributes
                             & stat.FILE_ATTRIBUTE_REPARSE_POINT)
            self.assertEqual((copied / "intro.bik").read_bytes(), b"movie")
            shutil.rmtree(staged)
            self.assertEqual((movies / "intro.bik").read_bytes(), b"movie")
            os.rmdir(root / "data/Movies")  # remove the junction, not its target

    def test_mounts_what_a_linked_directory_in_the_original_holds(self):
        """os.walk lists a POSIX directory symlink but does not enter it by default."""
        islink = os.path.islink
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            (root / "data/Sound").mkdir()
            (root / "data/Sound/voice.xma").write_bytes(b"voice")
            staged = Path(tmp) / "staged"
            with mock.patch("os.path.islink",
                            lambda path: Path(path).name == "Sound" or islink(path)), \
                    mock.patch.object(options, "_add_unchanged", shutil.copyfile):
                options.stage_resolution_resources(root, staged)
            self.assertEqual((staged / "data/Sound/voice.xma").read_bytes(), b"voice")
    def test_unreadable_directory_fails_instead_of_mounting_part_of_the_game(self):
        scandir = os.scandir

        def refuse_sound(path):
            if Path(path).name == "Sound":
                raise PermissionError(13, "refused", str(path))
            return scandir(path)

        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            (root / "data/Sound").mkdir()
            staged = Path(tmp) / "staged"
            with mock.patch("os.scandir", refuse_sound), \
                    mock.patch.object(options, "_add_unchanged", shutil.copyfile):
                with self.assertRaises(PermissionError):
                    options.stage_resolution_resources(root, staged)

    def stage_with_links(self, links):
        """Stage a game holding directory links, copying no more than a few files."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            root = game_fixture(tmp / "original")
            (tmp / "local/host").mkdir(parents=True)
            (root / "data/a").mkdir()
            (root / "data/b").mkdir()
            (root / "data/a/voice.xma").write_bytes(b"voice")
            created = []
            copies = []

            def bounded_copy(source, target):
                copies.append(target)
                if len(copies) > 40:
                    raise AssertionError("the walk went around a directory loop")
                shutil.copyfile(source, target)

            try:
                for link, target in links:
                    link_directory(tmp / target, root / link)
                    created.append(root / link)
                with mock.patch.object(options, "_add_unchanged", bounded_copy):
                    options.stage_resolution_resources(root, tmp / "local/host/staged")
                return sorted(path.relative_to(tmp / "local/host/staged").as_posix()
                              for path in (tmp / "local/host/staged").rglob("voice.xma"))
            finally:
                for link in created:
                    unlink_directory(link)

    def test_refuses_directory_links_that_form_a_loop(self):
        cases = {
            "to its own directory": [("data/a/self", "original/data/a")],
            "to an ancestor": [("data/a/up", "original/data")],
            "to the game root": [("data/a/root", "original")],
            "to a directory above the game": [("data/a/above", ".")],
            "to the private output": [("data/a/out", "local")],
            "between two directories": [("data/a/to_b", "original/data/b"),
                                        ("data/b/to_a", "original/data/a")],
        }
        for name, links in cases.items():
            with self.subTest(name), self.assertRaisesRegex(ValueError, "loop"):
                self.stage_with_links(links)

    def test_two_links_to_one_directory_are_not_a_loop(self):
        links = [("data/b/first", "original/data/a"), ("data/b/second", "original/data/a")]
        self.assertEqual(self.stage_with_links(links),
                         ["data/a/voice.xma", "data/b/first/voice.xma",
                          "data/b/second/voice.xma"])

    def test_missing_language_table_does_not_publish_a_mount(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            menu = root / "data/Menu/uioption.uitb"
            menu.parent.mkdir(parents=True)
            menu.write_bytes(ui.encode(fixture()))
            staged = root / "staged"
            self.assertTrue(hasattr(options, "stage_resolution_resources"))
            with self.assertRaises(FileNotFoundError):
                options.stage_resolution_resources(root, staged)
            self.assertFalse(staged.exists())

    def test_rejects_repeated_application(self):
        transformed = options.add_resolution_entry(fixture())
        with self.assertRaisesRegex(ValueError, "already"):
            options.add_resolution_entry(transformed)

    def test_rejects_missing_anchor(self):
        doc = fixture()
        modified = tuple(t._replace(value=b"OTHER") if t.value == b"BT_OptionBGM" else t
                         for t in doc.tokens)
        with self.assertRaisesRegex(ValueError, "anchor"):
            options.add_resolution_entry(doc._replace(tokens=modified))

    def test_rejects_conflicting_class_id(self):
        doc = fixture()
        extra = tuple(node("BUTTON", "AnotherButton", prop("CLASSID", 0x03901008)))
        with self.assertRaisesRegex(ValueError, "already"):
            options.add_resolution_entry(doc._replace(tokens=doc.tokens + extra))

    def test_adds_anti_aliasing_row_between_resolution_and_the_contrast_example(self):
        both = video_rows(fixture())
        at = positions(both)
        self.assertEqual([at[0x0390500A], at[0x03901009], at[0x03904009]],
                         [(430, 490), (458, 494), (925, 494)])
        self.assertEqual(at[0x03905007], (460, 536))
        # Resolution and the original rows stay where the first row left them.
        self.assertEqual([at[0x03905009], at[0x03901008], at[0x03904008]],
                         [(430, 452), (458, 456), (925, 456)])
        self.assertEqual([at[0x03905008], at[0x03901007], at[0x03906007]],
                         [(430, 398), (462, 402), (840, 402)])
        sizes = {identifier: size for _, identifier, _, size in declarations(both)}
        self.assertEqual([sizes[0x0390500A], sizes[0x03901009], sizes[0x03904009]],
                         [(738, 38), (445, 30), (200, 34)])
        # No two vertical bands overlap down to the footer.
        self.assertLessEqual(at[0x03905009][1] + sizes[0x03905009][1], at[0x0390500A][1])
        self.assertLessEqual(at[0x03904009][1] + sizes[0x03904009][1], at[0x03905007][1])
        self.assertLessEqual(at[0x03905007][1] + sizes[0x03905007][1], FOOTER_Y)

    def test_anti_aliasing_controls_follow_the_resolution_row_in_order(self):
        both = video_rows(fixture())
        self.assertEqual(attached_to_options(both)[-6:], [0x03905009, 0x03901008, 0x03904008,
                                                          0x0390500A, 0x03901009, 0x03904009])
        added = [entry[:3] for entry in declarations(both)
                 if b"Resolution" in entry[0] or b"AntiAliasing" in entry[0]]
        self.assertEqual(added, [
            (b"IM_OptionResolution", 0x03905009, None),
            (b"BT_OptionResolution", 0x03901008, 1945),
            (b"TT_OptionResolutionValue", 0x03904008, 1946),
            (b"IM_OptionAntiAliasing", 0x0390500A, None),
            (b"BT_OptionAntiAliasing", 0x03901009, 1947),
            (b"TT_OptionAntiAliasingValue", 0x03904009, 1948),
        ])

    def test_anti_aliasing_entry_changes_nothing_else(self):
        first = options.add_resolution_entry(fixture())
        both = options.add_anti_aliasing_entry(first)
        self.assertEqual(first, options.add_resolution_entry(fixture()))
        self.assertEqual(ui.decode(ui.encode(both)), both)
        self.assertEqual(both.sources, first.sources)
        expected = {**positions(first), 0x03905007: (460, 536)}
        self.assertEqual({k: v for k, v in positions(both).items() if k in expected}, expected)
        for entry in declarations(first):
            self.assertIn(entry, declarations(both))

    def test_anti_aliasing_entry_rejects_collisions_with_classes_and_texts(self):
        first = options.add_resolution_entry(fixture())
        extras = [prop("CLASSID", identifier)
                  for identifier in (0x0390500A, 0x03901009, 0x03904009)]
        extras += [[*prop("CLASSID", 0x03809999), *prop("TEXTID", identifier)]
                   for identifier in (1947, 1948)]
        for body in extras:
            with self.subTest(body[-1].value), self.assertRaisesRegex(ValueError, "already"):
                taken = first.tokens + tuple(node("BUTTON", "Other", body))
                options.add_anti_aliasing_entry(first._replace(tokens=taken))
        with self.assertRaisesRegex(ValueError, "already"):
            options.add_anti_aliasing_entry(options.add_anti_aliasing_entry(first))

    def test_rejects_an_attachment_of_a_new_class_before_it_is_declared(self):
        # Declaring the class would turn the dangling attachment into a second
        # control with the same ID, and the host refuses a row with two.
        for identifier in (0x03905009, 0x03901008, 0x03904008):
            with self.subTest(hex(identifier)), self.assertRaisesRegex(ValueError, "already"):
                options.add_resolution_entry(fixture(*item(identifier, 10, 20)))
        for identifier in (0x0390500A, 0x03901009, 0x03904009):
            first = options.add_resolution_entry(fixture())
            dangling = options.add_resolution_entry(fixture(*item(identifier, 10, 20)))
            with self.subTest(hex(identifier)), self.assertRaisesRegex(ValueError, "already"):
                options.add_anti_aliasing_entry(dangling)
            # A reference in any other form counts too.
            reference = (text("CLASSID"), punctuation("("), number(identifier), punctuation(")"))
            with self.subTest(hex(identifier)), self.assertRaisesRegex(ValueError, "already"):
                options.add_anti_aliasing_entry(first._replace(tokens=first.tokens + reference))

    def test_anti_aliasing_entry_needs_the_resolution_row_and_the_example(self):
        with self.assertRaisesRegex(ValueError, "anchor"):
            options.add_anti_aliasing_entry(fixture())
        first = options.add_resolution_entry(fixture())
        moved = tuple(t._replace(value=0x03905FFF) if t.value == 0x03905007 else t
                      for t in first.tokens)
        with self.assertRaisesRegex(ValueError, "anchor"):
            options.add_anti_aliasing_entry(first._replace(tokens=moved))

    def test_private_mount_replaces_exactly_the_menu_and_five_tables(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            (root / "data/other.bin").write_bytes(b"untouched")
            before = {path.relative_to(root): path.read_bytes()
                      for path in root.rglob("*") if path.is_file()}
            staged = Path(tmp) / "staged"
            options.stage_resolution_resources(root, staged)
            self.assertEqual({path.relative_to(root): path.read_bytes()
                              for path in root.rglob("*") if path.is_file()}, before)
            changed = [path for path, data in before.items()
                       if (staged / path).read_bytes() != data]
            self.assertEqual(set(changed), {Path("data/Menu/uioption.uitb"), *(
                Path("data/Text") / lang / f"defaulttexttable0000_{lang.lower()}.txt"
                for lang in AA_LABELS
            )})
            for lang, label in AA_LABELS.items():
                table = Path("data/Text") / lang / f"defaulttexttable0000_{lang.lower()}.txt"
                result = (staged / table).read_bytes()
                self.assertTrue(result.startswith(before[table]), lang)
                self.assertIn(f'1947 "{label}"\r\n1948 "Off"\r\n'.encode("cp1252"), result)
                self.assertIn(b'1946 "1080p"\r\n', result)

    def test_a_used_anti_aliasing_text_id_does_not_publish_a_mount(self):
        for identifier in (1947, 1948):
            with self.subTest(identifier), tempfile.TemporaryDirectory() as tmp:
                root = game_fixture(Path(tmp) / "original")
                table = root / "data/Text/GER/defaulttexttable0000_ger.txt"
                table.write_bytes(f'{identifier} "Used"\r\n'.encode("ascii"))
                with self.assertRaisesRegex(ValueError, "already"):
                    options.stage_resolution_resources(root, Path(tmp) / "staged")
                self.assertFalse((Path(tmp) / "staged").exists())

    def test_adds_display_mode_row_at_the_measured_positions(self):
        at = positions(three_rows(fixture()))
        expected = {
            # The three video rows: background, then button and value 4 px lower.
            0x03905009: (430, 426), 0x03901008: (458, 430), 0x03904008: (925, 430),
            0x0390500A: (430, 464), 0x03901009: (458, 468), 0x03904009: (925, 468),
            0x0390500B: (430, 502), 0x0390100A: (458, 506), 0x0390400A: (830, 506),
            # Vibration, both columns, 12 px up from where the first row left it.
            0x03905006: (430, 330), 0x03901006: (462, 336), 0x03906006: (880, 336),
            0x03805005: (0, 324), 0x03805006: (376, 324), 0x03804003: (150, 336),
            # Contrast, both columns, 10 px up; the example picture moves down.
            0x03905008: (430, 388), 0x03901007: (462, 392), 0x03906007: (840, 392),
            0x03805009: (0, 380), 0x0380500A: (376, 380), 0x03804005: (150, 392),
            0x03905007: (460, 540),
        }
        self.assertEqual({identifier: at[identifier] for identifier in expected}, expected)

    def test_no_group_overlaps_the_next_one_in_either_column(self):
        at = positions(three_rows(fixture()))
        # Heights of the game's controls; the new rows are clones of them.
        right = [
            [(0x03905005, 38), (0x03901005, 30), (0x03906005, 30)],
            [(0x03905006, 38), (0x03901006, 30), (0x03906006, 30)],
            [(0x03905008, 38), (0x03901007, 30), (0x03906007, 28)],
            [(0x03905009, 38), (0x03901008, 30), (0x03904008, 34)],
            [(0x0390500A, 38), (0x03901009, 30), (0x03904009, 34)],
            [(0x0390500B, 38), (0x0390100A, 30), (0x0390400A, 34)],
            [(0x03905007, 70)],
        ]
        left = [
            [(0x03805003, 56), (0x03805004, 56), (0x03804002, 34)],
            [(0x03805005, 56), (0x03805006, 56), (0x03804003, 34)],
            [(0x03805009, 56), (0x0380500A, 56), (0x03804005, 34)],
        ]
        for column in (right, left):
            for upper, lower in zip(column, column[1:]):
                self.assertLessEqual(max(at[i][1] + height for i, height in upper),
                                     min(at[i][1] for i, _ in lower), hex(upper[0][0]))
        self.assertLessEqual(at[0x03905007][1] + 70, FOOTER_Y)

    def test_display_mode_controls_follow_the_other_rows_with_their_own_sizes(self):
        three = three_rows(fixture())
        self.assertEqual(attached_to_options(three)[-9:], [0x03905009, 0x03901008, 0x03904008,
                                                           0x0390500A, 0x03901009, 0x03904009,
                                                           0x0390500B, 0x0390100A, 0x0390400A])
        found = declarations(three)
        added = [entry for entry in found if b"DisplayMode" in entry[0]]
        self.assertEqual(added, [
            (b"IM_OptionDisplayMode", 0x0390500B, None, (738, 38)),
            (b"BT_OptionDisplayMode", 0x0390100A, 1949, (350, 30)),
            (b"TT_OptionDisplayModeValue", 0x0390400A, 1950, (325, 34)),
        ])
        for entry in declarations(video_rows(fixture())):
            self.assertIn(entry, found)

    def test_display_mode_entry_changes_nothing_else(self):
        two = video_rows(fixture())
        three = options.add_display_mode_entry(two)
        self.assertEqual(two, video_rows(fixture()))
        self.assertEqual(ui.decode(ui.encode(three)), three)
        self.assertEqual(three.sources, two.sources)
        before, after = positions(two), positions(three)
        for identifier in (0x03905001, 0x03901001):
            self.assertEqual(after[identifier], before[identifier])
        # Only heights move: every earlier control keeps its column.
        self.assertEqual({k: after[k][0] for k in before}, {k: x for k, (x, _) in before.items()})

    def test_display_mode_entry_rejects_collisions_with_classes_and_texts(self):
        two = video_rows(fixture())
        extras = [prop("CLASSID", identifier)
                  for identifier in (0x0390500B, 0x0390100A, 0x0390400A)]
        extras += [[*prop("CLASSID", 0x03809999), *prop("TEXTID", identifier)]
                   for identifier in (1949, 1950)]
        for body in extras:
            with self.subTest(body[-1].value), self.assertRaisesRegex(ValueError, "already"):
                taken = two.tokens + tuple(node("BUTTON", "Other", body))
                options.add_display_mode_entry(two._replace(tokens=taken))
        # A dangling attachment would become a second control with that ID.
        for identifier in (0x0390500B, 0x0390100A, 0x0390400A):
            dangling = video_rows(fixture(*item(identifier, 10, 20)))
            with self.subTest(hex(identifier)), self.assertRaisesRegex(ValueError, "already"):
                options.add_display_mode_entry(dangling)
        with self.assertRaisesRegex(ValueError, "already"):
            options.add_display_mode_entry(options.add_display_mode_entry(two))

    def test_display_mode_entry_needs_every_row_it_moves(self):
        with self.assertRaisesRegex(ValueError, "anchor"):
            options.add_display_mode_entry(options.add_resolution_entry(fixture()))
        two = video_rows(fixture())
        for identifier in (0x03906006, 0x03805005, 0x03901007, 0x03804005, 0x03905007,
                           0x03905009, 0x0390400A - 1):
            gone = tuple(t._replace(value=0x03905FFF) if t.kind == 5 and t.value == identifier
                         else t for t in two.tokens)
            with self.subTest(hex(identifier)), self.assertRaisesRegex(ValueError, "anchor"):
                options.add_display_mode_entry(two._replace(tokens=gone))
            twice = two.tokens + tuple(item(identifier, 10, 20))
            with self.subTest(hex(identifier)), self.assertRaisesRegex(ValueError, "anchor"):
                options.add_display_mode_entry(two._replace(tokens=twice))

    def test_private_mount_names_the_display_mode_in_every_language(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            staged = Path(tmp) / "staged"
            options.stage_resolution_resources(root, staged)
            for lang, (label, value) in MODE_TEXTS.items():
                table = Path("data/Text") / lang / f"defaulttexttable0000_{lang.lower()}.txt"
                self.assertIn(f'1949 "{label}"\r\n1950 "{value}"\r\n'.encode("cp1252"),
                              (staged / table).read_bytes(), lang)

    def test_a_used_display_mode_text_id_does_not_publish_a_mount(self):
        for identifier in (1949, 1950):
            with self.subTest(identifier), tempfile.TemporaryDirectory() as tmp:
                root = game_fixture(Path(tmp) / "original")
                table = root / "data/Text/ITA/defaulttexttable0000_ita.txt"
                table.write_bytes(f'{identifier} "Used"\r\n'.encode("ascii"))
                with self.assertRaisesRegex(ValueError, "already"):
                    options.stage_resolution_resources(root, Path(tmp) / "staged")
                self.assertFalse((Path(tmp) / "staged").exists())

    def test_staged_first_page_restores_contrast_and_adds_language_and_video(self):
        menu = staged_menu()
        at = positions(menu)
        sizes = {identifier: dimensions for _, identifier, _, dimensions in declarations(menu)}
        original = three_rows(fixture())
        first_page_rows = [
            (0x03905001, 122), (0x03905002, 160), (0x03905003, 198), (0x03905004, 252),
            (0x03905005, 290), (0x03905006, 330), (0x03905008, 388), (0x0390500C, 516),
            (0x0390500D, 554),
        ]
        self.assertTrue(all(identifier in at for identifier, _ in first_page_rows))
        self.assertEqual([at[identifier] for identifier, _ in first_page_rows],
                         [(430, y) for _, y in first_page_rows])
        self.assertEqual([sizes[identifier] for identifier, _ in first_page_rows], [(738, 38)] * 9)
        self.assertEqual(at[0x03905007], (460, 432))
        self.assertEqual(sizes[0x03905007], (680, 70))
        self.assertEqual(node_values(menu, b"IMAGE", b"IM_Contrast_EX"),
                         node_values(original, b"IMAGE", b"IM_Contrast_EX"))

        self.assertEqual([at[identifier] for identifier in (0x0390100B, 0x0390400B, 0x0390100C)],
                         [(458, 520), (925, 520), (458, 558)])
        self.assertEqual([sizes[identifier] for identifier in (0x0390100B, 0x0390400B, 0x0390100C)],
                         [(445, 30), (200, 34), (445, 30)])
        self.assertEqual(attached_to_options(menu)[:27],
                         attached_to_options(original)[:22] +
                         [0x0390500C, 0x0390100B, 0x0390400B, 0x0390500D, 0x0390100C])

        self.assertEqual([at[identifier] for identifier in (0x00605005, 0x00603002)],
                         [(0, 612), (260, 630)])
        help_text = node_values(menu, b"TEXT", b"TT_OptionHelp")
        self.assertEqual(property_value(help_text, b"TEXTID"), 514)

        first_column = [(0x03805001, 0x03805002, 0x03804001), (0x03805003, 0x03805004, 0x03804002),
                        (0x03805005, 0x03805006, 0x03804003), (0x03805009, 0x0380500A, 0x03804005)]
        for band, y in zip(first_column, (110, 244, 324, 380)):
            self.assertEqual([at[i] for i in band], [(0, y), (376, y), (150, y + 12)])
            self.assertEqual([sizes[i] for i in band], [(376, 56), (40, 56), (200, 34)])
        self.assert_vertical_clearance(at, sizes, first_column)
        original_buttons = range(0x03901001, 0x03901008)
        original_sliders = range(0x03906001, 0x03906008)
        first_groups = [(bg, button, slider) for (bg, _), button, slider
                        in zip(first_page_rows, original_buttons, original_sliders)]
        first_groups += [(0x03905007,), (0x0390500C, 0x0390100B, 0x0390400B),
                         (0x0390500D, 0x0390100C), (0x00605005,), (0x00603002,)]
        self.assert_vertical_clearance(at, sizes, first_groups)
        for bg, button, value in first_groups[:7] + [first_groups[8]]:
            self.assert_content_fits(at, sizes, bg, button, value)

    def test_staged_video_page_starts_hidden_in_focus_order(self):
        menu = staged_menu()
        at = positions(menu)
        controls = {identifier: (name, text_id, dimensions)
                    for name, identifier, text_id, dimensions in declarations(menu)}
        ids = [(0x03905009, 0x03901008, 0x03904008), (0x0390500A, 0x03901009, 0x03904009),
               (0x0390500B, 0x0390100A, 0x0390400A), (0x0390500E, 0x0390100D, 0x0390400C),
               (0x0390500F, 0x0390100E, 0x0390400D), (0x03905010, 0x0390100F, 0x0390400E)]
        self.assertEqual(attached_to_options(menu)[27:], [identifier for row in ids for identifier in row])
        sizes = {identifier: control[2] for identifier, control in controls.items()}
        for row, y, label in zip(ids, (122, 166, 210, 254, 298, 342),
                                 (1945, 1947, 1949, 1954, 1956, 1958)):
            background, button, value = row
            value_x = 830 if label == 1949 else 925
            widths = (350, 325) if label == 1949 else (445, 200)
            self.assertEqual([at[i] for i in row], [(430, y), (458, y + 4), (value_x, y + 4)])
            self.assertEqual([sizes[i] for i in row], [(738, 38), (widths[0], 30), (widths[1], 34)])
            self.assertEqual([controls[i][1] for i in row], [None, label, label + 1])
            self.assert_content_fits(at, sizes, background, button, value)
            for kind, identifier in zip((b"IMAGE", b"BUTTON", b"TEXT", b"SLIDER"), row):
                self.assertEqual(property_value(node_values(menu, kind, controls[identifier][0]),
                                                b"ATTRIBUTE"), 18)
        self.assert_vertical_clearance(at, sizes, ids)

        band = (0x0380500B, 0x0380500C, 0x03804006)
        self.assertEqual(attached_to_options(menu, b"SN_Option1")[-3:], list(band))
        self.assertEqual([at[i] for i in band], [(0, 110), (376, 110), (150, 122)])
        self.assertEqual([sizes[i] for i in band], [(376, 56), (40, 56), (200, 34)])
        self.assertEqual(controls[band[-1]][1], 1953)
        self.assertEqual(at[band[1]][0] + sizes[band[1]][0], 416)
        self.assertLessEqual(416, at[ids[0][0]][0])
        for kind, identifier in zip((b"IMAGE", b"IMAGE", b"TEXT"), band):
            self.assertEqual(property_value(node_values(menu, kind, controls[identifier][0]),
                                            b"ATTRIBUTE"), 18)

        for kind, identifier, attribute, label in (
                (b"IMAGE", 0x0390500C, 19, None), (b"BUTTON", 0x0390100B, 3, 1951),
                (b"TEXT", 0x0390400B, 19, 1952), (b"IMAGE", 0x0390500D, 19, None),
                (b"BUTTON", 0x0390100C, 3, 1953)):
            name, text_id, _ = controls[identifier]
            self.assertEqual(text_id, label)
            self.assertEqual(property_value(node_values(menu, kind, name), b"ATTRIBUTE"), attribute)
        self.assertEqual(len(controls), len(declarations(menu)))
        self.assertEqual(len(at), len(options._items(list(menu.tokens))))

    def assert_vertical_clearance(self, at, sizes, groups):
        for upper, lower in zip(groups, groups[1:]):
            self.assertLessEqual(max(at[i][1] + sizes[i][1] for i in upper),
                                 min(at[i][1] for i in lower), (upper, lower))

    def assert_content_fits(self, at, sizes, background, button, value):
        left, top = at[background]
        width, height = sizes[background]
        for identifier in (button, value):
            x, y = at[identifier]
            w, h = sizes[identifier]
            self.assertGreaterEqual(x, left)
            self.assertGreaterEqual(y, top)
            self.assertLessEqual(x + w, left + width)
            self.assertLessEqual(y + h, top + height)
        self.assertLessEqual(at[button][0] + sizes[button][0], at[value][0])

    def test_stages_five_cp1252_tables_with_the_approved_page_strings(self):
        strings = {
            "ENG": ("Language (restart)", "English", "Video", "On", "Anisotropic filtering"),
            "FRA": ("Langue (relance)", "Fran\xe7ais", "Vid\xe9o", "Activ\xe9", "Filtrage anisotrope"),
            "GER": ("Sprache (Neustart)", "Deutsch", "Video", "Ein", "Anisotrope Filterung"),
            "ITA": ("Lingua (riavvio)", "Italiano", "Video", "Attivato", "Filtro anisotropico"),
            "SPA": ("Idioma (reinicio)", "Espa\xf1ol", "V\xeddeo", "Activado", "Filtro anis\xf3tropo"),
        }
        distance = {"ENG": "Draw distance", "FRA": "Distance d'affichage", "GER": "Sichtweite",
                    "ITA": "Distanza visiva", "SPA": "Distancia de dibujado"}
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            staged = Path(tmp) / "staged"
            options.stage_resolution_resources(root, staged)
            for lang, (label, name, video, on, filtering) in strings.items():
                table = Path("data/Text") / lang / f"defaulttexttable0000_{lang.lower()}.txt"
                actual = (staged / table).read_bytes()
                expected = (f'1951 "{label}"\r\n1952 "{name}"\r\n1953 "{video}"\r\n1954 "VSync"\r\n'
                            f'1955 "{on}"\r\n1956 "{filtering}"\r\n1957 "4x"\r\n'
                            f'1958 "{distance[lang]}"\r\n1959 "1x"\r\n').encode("cp1252")
                self.assertTrue(actual.endswith(expected), lang)

    def test_video_pages_refuse_conflicting_classes_and_texts_before_creating_the_mount(self):
        for extra in (item(0x0380500B, 0, 110), item(0x03901002, 460, 164),
                      node("BUTTON", "Duplicate", prop("CLASSID", 0x03901002)),
                      node("TEXT", "TextTaken", prop("TEXTID", 1953)),
                      node("TEXT", "ResolutionTextTaken", prop("TEXTID", 1945))):
            with self.subTest(extra=extra), tempfile.TemporaryDirectory() as tmp:
                root = game_fixture(Path(tmp) / "original")
                menu = root / "data/Menu/uioption.uitb"
                original = fixture()
                menu.write_bytes(ui.encode(original._replace(tokens=original.tokens + tuple(extra))))
                staged = Path(tmp) / "staged"
                with self.assertRaisesRegex(ValueError, "already|duplicate|ambiguous attachment"):
                    options.stage_resolution_resources(root, staged)
                self.assertFalse(staged.exists())

    def test_video_pages_require_all_layer_attachments_and_class_templates(self):
        original = fixture()
        for kind, name in ((b"LAYER", b"SN_Option"), (b"IMAGE", b"IM_OptionVol_right"),
                           (b"SLIDER", b"SD_OptionSE")):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                root = game_fixture(Path(tmp) / "original")
                menu = root / "data/Menu/uioption.uitb"
                start, end = options._node(list(original.tokens), kind, name)
                tokens = original.tokens[:start] + original.tokens[end + 1:]
                menu.write_bytes(ui.encode(original._replace(tokens=tokens)))
                staged = Path(tmp) / "staged"
                with self.assertRaisesRegex(ValueError, "anchor"):
                    options.stage_resolution_resources(root, staged)
                self.assertFalse(staged.exists())

    def test_writes_only_the_replacements_into_a_new_folder(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = game_fixture(Path(tmp) / "original")
            staged, overlay = Path(tmp) / "staged", Path(tmp) / "overlay"
            options.stage_resolution_resources(root, staged)
            options.write_replacements(root, overlay)
            written = sorted(p.relative_to(overlay) for p in overlay.rglob("*") if p.is_file())
            self.assertEqual(len(written), 6)
            for path in written:
                self.assertEqual((overlay / path).read_bytes(), (staged / path).read_bytes())
            with self.assertRaises(FileExistsError):
                options.write_replacements(root, overlay)

    def test_used_video_text_ids_in_tables_prevent_staging(self):
        for identifier in range(1951, 1960):
            with self.subTest(identifier), tempfile.TemporaryDirectory() as tmp:
                root = game_fixture(Path(tmp) / "original")
                table = root / "data/Text/SPA/defaulttexttable0000_spa.txt"
                table.write_bytes(f'{identifier} "Used"\r\n'.encode("ascii"))
                staged = Path(tmp) / "staged"
                with self.assertRaisesRegex(ValueError, "already"):
                    options.stage_resolution_resources(root, staged)
                self.assertFalse(staged.exists())

    def test_adds_localized_text_without_altering_existing_bytes(self):
        original = b'1 "Original"\r\n2 "Texto"'
        result = options.add_resolution_strings(original, "SPA", 1920, 1080)
        self.assertTrue(result.startswith(original + b"\r\n"))
        self.assertIn(b'1945 "Resoluci\xf3n"\r\n', result)
        self.assertIn(b'1946 "1920 x 1080"\r\n', result)

    def test_rejects_text_id_collision_and_unknown_language(self):
        with self.assertRaisesRegex(ValueError, "already"):
            options.add_resolution_strings(b'1945 "Existing"\r\n', "ENG", 1280, 720)
        with self.assertRaisesRegex(ValueError, "language"):
            options.add_resolution_strings(b'', "JPN", 1280, 720)

    def test_rejects_unsupported_resolution(self):
        with self.assertRaisesRegex(ValueError, "resolution"):
            options.add_resolution_strings(b'', "ENG", 640, 480)


if __name__ == "__main__":
    unittest.main()
