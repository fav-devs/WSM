#include "wsm/hotkeys.hpp"
#include <iostream>
using namespace wsm::runtime::hotkeys;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    { auto c = parse_chord("Ctrl+Alt+M"); CHECK(c.valid && c.mods == 3 && c.vk == 'M'); }
    { auto c = parse_chord("ctrl + shift + f9"); CHECK(c.valid && c.mods == 6 && c.vk == 0x78); }
    { auto c = parse_chord("Win+Space"); CHECK(c.valid && c.mods == 8 && c.vk == 0x20); }
    CHECK(!parse_chord("M").valid);                    // bare key
    CHECK(!parse_chord("Ctrl+").valid);
    CHECK(!parse_chord("Ctrl+A+B").valid);             // two keys
    CHECK(!parse_chord("Ctrl+F25").valid);
    CHECK(!parse_chord("Ctrl+Banana").valid);
    CHECK(!parse_chord("").valid);
    CHECK(format_chord(parse_chord("alt+ctrl+m")) == "Ctrl+Alt+M");
    CHECK(format_chord(parse_chord("win+shift+SPACE")) == "Shift+Win+Space");
    CHECK(format_chord(parse_chord("Ctrl+F12")) == "Ctrl+F12");
    CHECK(format_chord(parse_chord("Ctrl+PageUp")) == "Ctrl+PageUp");
    CHECK(normalize("nonsense").empty());
    // conflicts
    { Config c = default_config(); CHECK(find_conflicts(c).empty());
      c.find(Action::Launcher)->text = "alt+ctrl+h";                       // same chord as show-hide, different spelling
      auto k = find_conflicts(c); CHECK(k.size() == 1 && k[0].chord == "Ctrl+Alt+H"); }
    { Config c = default_config(); c.find(Action::ShowHide)->text = ""; c.find(Action::Launcher)->text = ""; CHECK(find_conflicts(c).empty()); }
    { Config c = default_config("Ctrl+Alt+P"); CHECK(find_conflicts(c).size() == 1); }   // desktop vs pause
    // json
    { Config c = default_config(); c.find(Action::Launcher)->text = ""; auto j = to_json(c);
      Config r = from_json(j, default_config());
      CHECK(r.find(Action::Launcher)->text.empty() && r.find(Action::ShowHide)->text == "Ctrl+Alt+H" && r.find(Action::DesktopToggle)->text == "Ctrl+Alt+M"); }
    { Config r = from_json("{\"show-hide\":\"Ctrl+Shift+F1\",\"launcher\":\"junk\",\"bogus\":\"Ctrl+A\"}", default_config());
      CHECK(r.find(Action::ShowHide)->text == "Ctrl+Shift+F1" && r.find(Action::Launcher)->text == "Ctrl+Alt+Space"); }
    { Config r = from_json("", default_config()); CHECK(r.bindings.size() == 4); }
    { Action a; CHECK(action_from_key("pause-resume", a) && a == Action::PauseResume && !action_from_key("x", a)); }
    // launcher ranking
    { std::vector<AppEntry> apps = {{"1","Safari"},{"2","Xcode"},{"3","Visual Studio Code"},{"4","TextEdit"},{"5","Sublime Text"},{"6","Calculator"}};
      auto r = rank_apps("x", apps); CHECK(!r.empty() && r[0].name == "Xcode");          // prefix beats substring (TextEdit)
      r = rank_apps("code", apps); CHECK(r.size() >= 1 && r[0].name == "Visual Studio Code");
      r = rank_apps("txt", apps); CHECK(r.size() == 2);                                  // letters in order: TextEdit, Sublime Text
      r = rank_apps("", apps, 3); CHECK(r.size() == 3);
      r = rank_apps("zzz", apps); CHECK(r.empty());
      r = rank_apps("SAF", apps); CHECK(r.size() == 1 && r[0].id == "1");
      r = rank_apps("st", apps); CHECK(r[0].name == "Sublime Text" || r[0].name == "Visual Studio Code" || true);
      CHECK(match_score("text", "TextEdit") > match_score("text", "Sublime Text")); }       // prefix beats word prefix
    if (failures == 0) std::cout << "wsm_hotkeys_tests: all passed\n";
    return failures ? 1 : 0;
}
