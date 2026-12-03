import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


class OptionsOverlayContracts(unittest.TestCase):
    def test_system_menu_row_opens_the_overlay(self):
        system = read("runtime/hle/system_exit.c")
        self.assertIn('strcpy(text->options_node, "rect_bar_08_mc");', system)
        self.assertIn("menu_open_request();", system)
        # The Options row is only added after the Exit row, so the native rows stay contiguous.
        self.assertIn("b->options = b->extra && system_add_row(", system)
        patches = read("games/xcde/patches.py")
        self.assertIn("0x70003b5b30: (0x97f806c8, _system_options_sound,", patches)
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
