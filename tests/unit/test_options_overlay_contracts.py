import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


class OptionsOverlayContracts(unittest.TestCase):
    def test_system_menu_row_opens_the_overlay(self):
        system = read("runtime/hle/system_exit.c")
        self.assertIn('strcpy(text->node8, "rect_bar_08_mc");', system)
        self.assertIn("menu_open_request();", system)
        # Options takes the seventh row only when the eighth is usable for Exit; otherwise Exit keeps the seventh.
        self.assertIn("system_row_available(c, ui, s->node) && system_row_available(c, ui, s->node8)", system)
        patches = read("games/xcde/patches.py")
        self.assertIn("0x70003b5b30: (0x97f806c8, _system_options_sound,", patches)
        self.assertIn("0x70003c49b4: (0x97f7cb27, _title_options_sound,", patches)
        self.assertIn("goto L_70003c49ac;", patches)
        title = read("runtime/hle/title_exit.c")
        self.assertIn('"Monado Options"', title)
        self.assertIn("menu_open_request();", title)
        self.assertIn('extern "C" void menu_open_request(void)', read("runtime/ui/menu_vk.cpp"))
        self.assertIn("void menu_open_request(void) {}", read("runtime/host/stubs.c"))

    def test_visual_settings_preview_the_scene(self):
        menu = read("runtime/ui/menu_vk.cpp")
        self.assertIn('extern "C" bool menu_options_scene_preview(void)', menu)
        self.assertIn("options_preview_fade(draw_data,", menu)
        post = read("runtime/nvn/vulkan/post.c")
        self.assertIn("const bool show_scene = !options || menu_options_scene_preview();", post)

    def test_hud_scaling_key_cannot_steal_another_hotkey(self):
        for path in ("runtime/host/settings_ini.c", "tools/launcher/launcher.cpp"):
            self.assertIn("xcde_hotkey_hud_config_resolve(", read(path), path)
        for path in ("runtime/ui/menu_vk.cpp", "tools/launcher/launcher.cpp"):
            self.assertIn("ImGui::BeginDisabled(xcde_hotkey_taken(", read(path), path)


if __name__ == "__main__":
    unittest.main()
