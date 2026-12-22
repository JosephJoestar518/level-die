// The in-game mod menu (F2 or a controller's Select+Start, PCSX2 renderer): one tab per page of
// tools/launcher/settings.json, the list the launcher uses too. A change is saved at once, the way the launcher saves it.
// Items marked "live" and the data cheats take effect at once; the others apply at the next start, and the menu says so.
// GODHAND_MOD_MENU=0 turns it off.
#include "godhand/mod_menu.h"
#include "godhand/cheats.h"
#include "godhand/engine_capture.h"
#include "godhand/log.h"
#include "godhand/lua_mods.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_game_menu.h"
#include "runtime/ps2_pnach.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if __has_include("pcsx2gs_api.h")
#include "pcsx2gs_api.h"
#define GODHAND_HAS_MOD_MENU 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // tar.exe for the dropped bundles
#include <shellapi.h> // the Saves and Debug tabs' folders
#endif

namespace godhand
{
#if defined(GODHAND_HAS_MOD_MENU)
    namespace
    {
        namespace fs = std::filesystem;

        // Just enough JSON for settings.json.
        struct Json
        {
            enum class Kind { Null, Bool, Number, String, Array, Object } kind = Kind::Null;
            bool boolean = false;
            double number = 0.0;
            std::string text;
            std::vector<Json> items;
            std::vector<std::pair<std::string, Json>> fields;

            const Json *find(const char *name) const
            {
                for (const auto &[key, value] : fields)
                    if (key == name)
                        return &value;
                return nullptr;
            }
            std::string str(const char *name, const std::string &fallback = {}) const
            {
                const Json *value = find(name);
                return value && value->kind == Kind::String ? value->text : fallback;
            }
            double num(const char *name, double fallback) const
            {
                const Json *value = find(name);
                return value && value->kind == Kind::Number ? value->number : fallback;
            }
            bool flag(const char *name) const
            {
                const Json *value = find(name);
                return value && value->kind == Kind::Bool && value->boolean;
            }
        };

        class JsonParser
        {
        public:
            explicit JsonParser(const std::string &source) : m_source(source) {}

            bool parse(Json &out)
            {
                return value(out);
            }

        private:
            void skip()
            {
                while (m_at < m_source.size() && std::isspace(static_cast<unsigned char>(m_source[m_at])))
                    ++m_at;
            }

            bool string(std::string &out)
            {
                if (m_at >= m_source.size() || m_source[m_at] != '"')
                    return false;
                for (++m_at; m_at < m_source.size(); ++m_at)
                {
                    const char c = m_source[m_at];
                    if (c == '"')
                    {
                        ++m_at;
                        return true;
                    }
                    if (c == '\\' && ++m_at < m_source.size())
                    {
                        const char escaped = m_source[m_at];
                        out += escaped == 'n' ? '\n' : escaped == 't' ? '\t' : escaped;
                    }
                    else
                        out += c;
                }
                return false;
            }

            bool value(Json &out)
            {
                skip();
                if (m_at >= m_source.size())
                    return false;
                const char c = m_source[m_at];
                if (c == '"')
                {
                    out.kind = Json::Kind::String;
                    return string(out.text);
                }
                if (c == '{' || c == '[')
                {
                    const bool object = c == '{';
                    out.kind = object ? Json::Kind::Object : Json::Kind::Array;
                    ++m_at;
                    skip();
                    if (m_at < m_source.size() && m_source[m_at] == (object ? '}' : ']'))
                    {
                        ++m_at;
                        return true;
                    }
                    for (;;)
                    {
                        skip();
                        std::string name;
                        if (object)
                        {
                            if (!string(name))
                                return false;
                            skip();
                            if (m_at >= m_source.size() || m_source[m_at++] != ':')
                                return false;
                        }
                        Json child;
                        if (!value(child))
                            return false;
                        if (object)
                            out.fields.emplace_back(std::move(name), std::move(child));
                        else
                            out.items.push_back(std::move(child));
                        skip();
                        if (m_at >= m_source.size())
                            return false;
                        const char next = m_source[m_at++];
                        if (next == (object ? '}' : ']'))
                            return true;
                        if (next != ',')
                            return false;
                    }
                }
                if (m_source.compare(m_at, 4, "true") == 0 || m_source.compare(m_at, 5, "false") == 0)
                {
                    out.kind = Json::Kind::Bool;
                    out.boolean = c == 't';
                    m_at += out.boolean ? 4u : 5u;
                    return true;
                }
                size_t used = 0u;
                try
                {
                    out.number = std::stod(m_source.substr(m_at, 32u), &used);
                }
                catch (const std::exception &)
                {
                    return false;
                }
                out.kind = Json::Kind::Number;
                m_at += used;
                return true;
            }

            const std::string &m_source;
            size_t m_at = 0u;
        };

        struct Option
        {
            std::string label;
            std::string value;
            std::vector<std::pair<std::string, std::string>> also;  // the option's "set": other keys it writes
            std::vector<std::pair<std::string, std::string>> items; // a preset's "items": the other settings it fills in
        };

        struct Item
        {
            std::string id, type, label, help, section, key, fallback, suffix;
            std::vector<Option> options;
            std::vector<const char *> labels; // options' labels, for the combo call
            std::vector<std::string> patches;
            int low = 0, high = 100, scale = 1; // scale: the setting holds the slider's value over this (100: 30% is 0.3)
            bool live = false;
            std::string needItem, needValue, needNot;
        };

        struct Page
        {
            std::string title, subtitle;
            std::vector<Item> items;
        };

        std::vector<Page> g_pages;
        std::map<std::string, const Item *> g_items;
        std::map<std::string, std::string> g_values;
        std::map<std::string, std::string> g_startValues; // as this run started: what "next start" items differ from
        std::vector<std::string> g_extraPatches;          // cheat lines the list doesn't know, kept as they are
        fs::path g_iniPath, g_pnachPath;
        bool g_saveFailed = false;

        std::vector<std::string> readLines(const fs::path &path)
        {
            std::vector<std::string> lines;
            std::ifstream input(path, std::ios::binary);
            for (std::string line; std::getline(input, line);)
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                lines.push_back(std::move(line));
            }
            return lines;
        }

        // Written to a temporary file first, so a failed write can't damage the settings.
        bool writeLines(const fs::path &path, const std::vector<std::string> &lines)
        {
            fs::path temporary = path;
            temporary += ".tmp";
            {
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                for (const std::string &line : lines)
                    output << line << "\r\n";
                if (!output)
                    return false;
            }
            std::error_code error;
            fs::rename(temporary, path, error);
            return !error;
        }

        bool getSetting(const std::vector<std::string> &lines, const std::string &section, const std::string &key, std::string &out)
        {
            const std::string header = "[" + section + "]";
            bool inside = false;
            for (const std::string &line : lines)
            {
                if (!line.empty() && line.front() == '[')
                    inside = line == header;
                else if (inside && line.rfind(key + "=", 0) == 0)
                {
                    out = line.substr(key.size() + 1u);
                    return true;
                }
            }
            return false;
        }

        void setSetting(std::vector<std::string> &lines, const std::string &section, const std::string &key, const std::string &value)
        {
            const std::string header = "[" + section + "]";
            bool inside = false;
            size_t headerAt = lines.size();
            for (size_t i = 0u; i < lines.size(); ++i)
            {
                if (!lines[i].empty() && lines[i].front() == '[')
                {
                    inside = lines[i] == header;
                    if (inside)
                        headerAt = i;
                }
                else if (inside && lines[i].rfind(key + "=", 0) == 0)
                {
                    lines[i] = key + "=" + value;
                    return;
                }
            }
            if (headerAt == lines.size())
            {
                lines.push_back(header);
                lines.push_back(key + "=" + value);
            }
            else
                lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(headerAt) + 1, key + "=" + value);
        }

        // Live graphics (in-game menu phase 2): the PCSX2 renderer's settings the DLL can change while it runs
        // (GSPcsx2Backend::ApplyLiveOptions, applied at its next field), by the environment variable each is read from;
        // empty for the rest. VSync, the tearing fix (swap chain) and "load all HD textures at start" act only when the
        // renderer opens, so they stay at the next start.
        std::string rendererVariable(const std::string &key)
        {
            if (key == "InternalResolution")
                return "PS2X_GS_SCALE";
            if (key.rfind("PS2X_PCSX2_", 0) != 0 || key == "PS2X_PCSX2_VSYNC" || key == "PS2X_PCSX2_BLIT_SWAP_CHAIN" ||
                key == "PS2X_PCSX2_TEXTURE_PRECACHE" || key == "PS2X_PCSX2_STRETCH")
                return {};
            return key;
        }

        // The native renderer's settings it reads every frame (engine_capture.cpp: setViewOption); empty for the rest.
        std::string viewVariable(const Item &item)
        {
            static const std::map<std::string, std::string> variables = {
                {"ResolutionScale", "SCALE"}, {"Msaa", "MSAA"}, {"Fxaa", "FXAA"}, {"Sharpen", "SHARPEN"}, {"Bloom", "BLOOM"}, {"MotionBlur", "MOTION_BLUR"},
                {"Shadows", "SHADOWS"}, {"ShadowSize", "SHADOW_SIZE"}, {"Hdr", "HDR"}, {"Exposure", "EXPOSURE"}, {"Ssao", "SSAO"}, {"Outline", "OUTLINE"},
                {"Vibrance", "VIBRANCE"}, {"Vignette", "VIGNETTE"}, {"Deband", "DEBAND"}, {"Mipmaps", "MIPMAPS"}, {"Anisotropic", "ANISO"}};
            const auto it = item.section == "NativeRenderer" ? variables.find(item.key) : variables.end();
            return it == variables.end() ? std::string() : "GODHAND_ENGINE_" + it->second;
        }

        Item readItem(const Json &json)
        {
            Item item;
            item.id = json.str("id");
            item.type = json.str("type");
            item.label = json.str("label");
            item.help = json.str("help");
            item.section = json.str("section", "Runtime");
            item.key = json.str("key");
            item.fallback = json.str("default");
            item.suffix = json.str("suffix");
            item.low = static_cast<int>(json.num("min", 0.0));
            item.high = static_cast<int>(json.num("max", 100.0));
            item.scale = std::max(1, static_cast<int>(json.num("scale", 1.0)));
            item.live = !viewVariable(item).empty() || json.flag("live") || item.type == "pnach" || !rendererVariable(item.key).empty() || item.id == "hud_area";
            if (const Json *options = json.find("options"))
                for (const Json &entry : options->items)
                {
                    Option option{entry.str("label"), entry.str("value"), {}};
                    if (const Json *also = entry.find("set"))
                        for (const auto &[key, value] : also->fields)
                            option.also.emplace_back(key, value.text);
                    if (const Json *fills = entry.find("items"))
                        for (const auto &[id, value] : fills->fields)
                            option.items.emplace_back(id, value.text);
                    item.options.push_back(std::move(option));
                }
            if (const Json *patches = json.find("patches"))
                for (const Json &entry : patches->items)
                    item.patches.push_back(entry.text);
            if (const Json *need = json.find("requires"))
            {
                item.needItem = need->str("item");
                item.needValue = need->str("value");
                item.needNot = need->str("not");
            }
            return item;
        }

        bool loadPages(const fs::path &file)
        {
            std::ifstream input(file, std::ios::binary);
            std::stringstream buffer;
            buffer << input.rdbuf();
            const std::string source = buffer.str();
            Json root;
            if (!input || !JsonParser(source).parse(root))
                return false;
            const Json *pages = root.find("pages");
            if (!pages)
                return false;
            for (const Json &entry : pages->items)
            {
                Page page{entry.str("title"), entry.str("subtitle"), {}};
                if (const Json *items = entry.find("items"))
                    for (const Json &item : items->items)
                        page.items.push_back(readItem(item));
                g_pages.push_back(std::move(page));
            }
            return !g_pages.empty();
        }

        void loadValues()
        {
            const std::vector<std::string> lines = readLines(g_iniPath);
            std::vector<std::string> enabled;
            for (std::string line : readLines(g_pnachPath))
                if (!line.empty())
                    enabled.push_back(std::move(line));
            std::set<std::string> known;
            for (const Page &page : g_pages)
                for (const Item &item : page.items)
                {
                    g_items[item.id] = &item;
                    std::string value = item.fallback;
                    if (item.type == "pnach")
                    {
                        known.insert(item.patches.begin(), item.patches.end());
                        const bool on = std::all_of(item.patches.begin(), item.patches.end(), [&](const std::string &patch)
                                                    { return std::find(enabled.begin(), enabled.end(), patch) != enabled.end(); });
                        value = on ? "1" : "0";
                    }
                    else
                        getSetting(lines, item.section, item.key, value);
                    g_values[item.id] = value;
                }
            for (const std::string &line : enabled)
                if (!known.count(line) && line.rfind("gametitle=", 0) != 0)
                    g_extraPatches.push_back(line);
            g_startValues = g_values;
        }

        bool isEnabled(const Item &item)
        {
            if (item.needItem.empty())
                return true;
            const auto need = g_items.find(item.needItem);
            if (need == g_items.end())
                return true;
            const std::string &value = g_values[item.needItem];
            const bool allowed = item.needValue.empty() ? value != item.needNot : value == item.needValue;
            return allowed && isEnabled(*need->second);
        }

        bool saveCheats()
        {
            std::vector<std::string> lines{"gametitle=SLUS-21503"};
            for (const Page &page : g_pages)
                for (const Item &item : page.items)
                    if (item.type == "pnach" && g_values[item.id] == "1")
                        lines.insert(lines.end(), item.patches.begin(), item.patches.end());
            lines.insert(lines.end(), g_extraPatches.begin(), g_extraPatches.end());
            const bool any = lines.size() > 1u;
            std::vector<std::string> settings = readLines(g_iniPath);
            setSetting(settings, "Runtime", "PS2X_PNACH", any ? "cheats.pnach" : "none");
            return writeLines(g_pnachPath, lines) && writeLines(g_iniPath, settings);
        }

        bool saveItem(const Item &item)
        {
            const std::string &value = g_values[item.id];
            std::vector<std::string> lines = readLines(g_iniPath);
            std::string current;
            // A key the file doesn't have stays out while it has the value the game uses anyway, as in the launcher.
            if (getSetting(lines, item.section, item.key, current) || value != item.fallback)
                setSetting(lines, item.section, item.key, value);
            for (const Option &option : item.options)
                if (option.value == value)
                    for (const auto &[key, extra] : option.also)
                        if (getSetting(lines, item.section, key, current) || !extra.empty())
                            setSetting(lines, item.section, key, extra);
            return writeLines(g_iniPath, lines);
        }

        void change(const Item &item, const std::string &value)
        {
            g_values[item.id] = value;
            if (item.type == "pnach")
            {
                g_saveFailed = !saveCheats();
                ps2x::pnach::requestReload();
                return;
            }
            g_saveFailed = !saveItem(item);
            // A preset fills in the settings it names; changing one of those by hand makes the preset Custom again, as in
            // the launcher.
            static bool filling = false;
            if (!filling)
            {
                filling = true;
                for (const Option &option : item.options)
                    if (option.value == value)
                        for (const auto &[id, filled] : option.items)
                            if (const auto it = g_items.find(id); it != g_items.end() && g_values[id] != filled)
                                change(*it->second, filled);
                for (const auto &[id, other] : g_items)
                    if (other != &item && g_values[id] != "custom")
                        for (const Option &option : other->options)
                            if (option.value == g_values[id] && std::any_of(option.items.begin(), option.items.end(), [&](const auto &fill)
                                                                            { return fill.first == item.id && fill.second != value; }))
                            {
                                change(*other, "custom");
                                break;
                            }
                filling = false;
            }
            if (const std::string view = viewVariable(item); !view.empty())
            {
                setViewOption(view, value);
                return;
            }
            if (const std::string variable = rendererVariable(item.key); !variable.empty())
            {
                _putenv_s(variable.c_str(), value.c_str());
                GSPcsx2Backend::ApplyLiveOptions();
            }
            else if (item.live)
                applyLiveOption(item.id, value);
        }

        int pendingRestart()
        {
            int count = 0;
            for (const auto &[id, item] : g_items)
                if (!item->live && g_values[id] != g_startValues[id])
                    ++count;
            return count;
        }

        // A slider's number as it is stored: 30 of 100 with scale 100 is 0.3.
        std::string sliderValue(const Item &item, int number)
        {
            if (item.scale == 1)
                return std::to_string(number);
            // In whole numbers: this runs on the renderer's thread, whose floating point rounds toward zero (0.3 came out
            // as 0.299999).
            std::string text = std::to_string(number / item.scale);
            int rest = number % item.scale;
            if (rest != 0)
                text += '.';
            for (int unit = item.scale / 10; rest != 0 && unit > 0; rest %= unit, unit /= 10)
                text += static_cast<char>('0' + rest / unit);
            return text;
        }

        void drawItem(const Pcsx2GsUi *ui, const Item &item, bool enabled)
        {
            const std::string value = g_values[item.id];
            const bool waits = !item.live && value != g_startValues[item.id];
            Pcsx2GsSetting row{item.label.c_str(), value.c_str(), waits ? "NEXT START" : "", PCSX2GS_ROW_TEXT, 0, 0.0f, 0};
            std::string shown;
            int current = -1, number = 0;
            if (item.type == "toggle" || item.type == "pnach")
                row.kind = PCSX2GS_ROW_TOGGLE, row.on = value == "1" ? 1 : 0;
            else if (item.type == "segmented" || item.type == "choice")
            {
                for (size_t i = 0u; i < item.options.size(); ++i)
                    if (item.options[i].value == value)
                        current = static_cast<int>(i);
                shown = current >= 0 ? item.options[static_cast<size_t>(current)].label : value;
                row.kind = PCSX2GS_ROW_CHOICE;
            }
            else if (item.type == "slider")
            {
                number = std::clamp(static_cast<int>(std::lround(std::atof(value.c_str()) * item.scale)), item.low, item.high);
                shown = std::to_string(number) + item.suffix;
                row.kind = PCSX2GS_ROW_SLIDER;
                row.fraction = static_cast<float>(number - item.low) / static_cast<float>(std::max(1, item.high - item.low));
            }
            else
                shown = value.empty() ? "Set in the launcher" : value;
            if (row.kind != PCSX2GS_ROW_TOGGLE)
                row.value = shown.c_str();
            const int step = ui->setting(&row);
            if (row.focused)
                ps2x::menu::setHelp(item.label, enabled || item.needItem.empty() || !g_items.count(item.needItem)
                                                    ? item.help : "Needs \"" + g_items[item.needItem]->label + "\" first. " + item.help);
            if (step == 0)
                return;
            if (row.kind == PCSX2GS_ROW_TOGGLE)
                change(item, row.on ? "0" : "1");
            else if (row.kind == PCSX2GS_ROW_CHOICE && !item.options.empty())
            {
                const int count = static_cast<int>(item.options.size());
                change(item, item.options[static_cast<size_t>((current < 0 ? 0 : current + step + count) % count)].value);
            }
            else if (row.kind == PCSX2GS_ROW_SLIDER)
            {
                const int range = item.high - item.low, stride = range >= 50 ? 5 : 1;
                const int next = std::clamp(step == 2 ? item.low + static_cast<int>(std::lround(row.fraction * range)) : number + step * stride, item.low, item.high);
                if (next != number)
                    change(item, sliderValue(item, next));
            }
        }

        void drawPage(const Pcsx2GsUi *ui, const Page &page)
        {
            if (g_saveFailed)
                ui->text_colored(0xFF5050FFu, "Could not save your settings. Check that leveldie.ini isn't read-only.");
            if (const int pending = pendingRestart())
                ui->text_colored(0xFF3084FFu, (std::to_string(pending) + (pending == 1 ? " change applies" : " changes apply") + " at the next start.").c_str());
            int id = 0;
            for (const Item &item : page.items)
            {
                ui->push_id(++id);
                const bool enabled = isEnabled(item);
                ui->begin_disabled(enabled ? 0 : 1);
                drawItem(ui, item, enabled);
                ui->end_disabled();
                ui->pop_id();
            }
        }

        // The Mods tab: the launcher's Mods page in the game (the owner: "make it also the mod menu"). The same mods
        // (a folder each in mods/ with a mod.json) and the same leveldie.ini [Mods] keys: Order, one per mod (1/0),
        // <id>.option<N> for its options, GODHAND_MODS_PNACH (the enabled patch files) and GODHAND_MODS_TEXTURES (the
        // enabled texture folders, the first the highest). Both take effect at once with the PCSX2 renderer: the patch
        // watcher's list and the renderer's texture folders follow them. A .zip bundle, a .pnach file or a texture
        // folder dropped on the game window is installed; the order and removing stay in the launcher.
        // mod.json besides name, version, author, description, type ("patch"/"textures"), patches, textures, path:
        // "api" (the mod format it is made for; this game reads kModApi), "dependencies" (other mods' ids or names,
        // turned on with it) and "options" ([{"name": ..., "patch": ...}]: extra patch files, a switch each). A mod of
        // type "script" lists .lua files ("scripts"), run by lua_mods.cpp; GODHAND_MODS_LUA holds the enabled ones.
        constexpr int kModApi = 1;

        struct ModOption
        {
            std::string name, patch;
            bool on = false;
        };
        struct Mod
        {
            std::string id, name, version, author, description, type, path, textures;
            std::vector<std::string> patches, dependencies, scripts;
            std::vector<ModOption> options;
            int api = 1;
            bool on = false;
            std::vector<std::string> log; // what happened to it: installed, missing files, dependencies
        };
        std::vector<Mod> g_mods;
        fs::path g_modsDir, g_exeDir;
        std::vector<std::string> g_installLog; // the last drop's results
        std::mutex g_watchMutex;
        std::vector<std::string> g_watched; // the cheats file and the enabled patch files (the watcher's list)
        std::string g_cheatFile;
        std::string g_liveTextures; // GODHAND_MODS_TEXTURES as the renderer has it

        // Dropped paths come as UTF-8; fs::path(std::string) would read them in the ANSI code page.
        fs::path utf8Path(const std::string &text)
        {
            return fs::path(std::u8string(reinterpret_cast<const char8_t *>(text.data()), text.size()));
        }
        std::string utf8(const fs::path &path)
        {
            const std::u8string text = path.u8string();
            return std::string(reinterpret_cast<const char *>(text.data()), text.size());
        }

        std::string title(const Mod &mod)
        {
            return mod.name.empty() ? mod.id : mod.name;
        }

        void note(Mod &mod, std::string line)
        {
            GH_INFO(Game, "mod " << mod.id << ": " << line);
            mod.log.push_back(std::move(line));
        }

        // A folder name for a mod: letters, digits and dashes (the launcher's mod_id).
        std::string modId(const std::string &name)
        {
            std::string id;
            for (const char c : name)
                if (static_cast<unsigned char>(c) < 0x80u && std::isalnum(static_cast<unsigned char>(c)))
                    id += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                else if (!id.empty() && id.back() != '-')
                    id += '-';
            while (!id.empty() && id.back() == '-')
                id.pop_back();
            return id.empty() ? "mod" : id;
        }

        std::string freeId(const std::string &name)
        {
            const std::string base = modId(name);
            std::string candidate = base;
            std::error_code error;
            for (int n = 2; fs::exists(g_modsDir / candidate, error); ++n)
                candidate = base + "-" + std::to_string(n);
            return candidate;
        }

        std::string textureFolder(const Mod &mod)
        {
            return !mod.path.empty() ? mod.path : (g_modsDir / mod.id / mod.textures).string();
        }

        Mod *findMod(const std::string &wanted)
        {
            for (Mod &mod : g_mods)
                if (mod.id == wanted || modId(mod.name) == modId(wanted))
                    return &mod;
            return nullptr;
        }

        // Why the mod can't be turned on; empty when it can.
        std::string blocker(const Mod &mod)
        {
            if (mod.type == "script" && !godhand::lua::enabled())
                return "Lua scripts are turned off (GODHAND_LUA=0).";
            if (mod.api > kModApi)
                return "Made for a newer version of the game (mod format " + std::to_string(mod.api) + ", this game reads " +
                       std::to_string(kModApi) + ").";
            for (const std::string &dependency : mod.dependencies)
            {
                const Mod *needed = findMod(dependency);
                if (!needed)
                    return "Needs the mod \"" + dependency + "\", which isn't installed.";
                if (needed->api > kModApi)
                    return "Needs the mod \"" + title(*needed) + "\", which is made for a newer version of the game.";
            }
            return {};
        }

        void loadMods()
        {
            g_mods.clear();
            const std::vector<std::string> lines = readLines(g_iniPath);
            std::map<std::string, Mod> found;
            std::error_code error;
            for (const fs::directory_entry &folder : fs::directory_iterator(g_modsDir, error))
            {
                std::ifstream input(folder.path() / "mod.json", std::ios::binary);
                if (!input)
                    continue;
                std::stringstream buffer;
                buffer << input.rdbuf();
                const std::string source = buffer.str();
                Json info;
                if (!JsonParser(source).parse(info))
                    continue;
                Mod mod;
                mod.id = folder.path().filename().string();
                mod.name = info.str("name");
                mod.version = info.str("version");
                mod.author = info.str("author");
                mod.description = info.str("description");
                mod.type = info.str("type");
                mod.path = info.str("path");
                mod.textures = info.str("textures", "textures");
                mod.api = static_cast<int>(info.num("api", 1.0));
                if (mod.type != "patch" && mod.type != "textures" && mod.type != "script")
                    continue;
                if (const Json *patches = info.find("patches"))
                    for (const Json &patch : patches->items)
                        if (patch.kind == Json::Kind::String)
                            mod.patches.push_back((folder.path() / patch.text).string());
                if (const Json *scripts = info.find("scripts"))
                    for (const Json &script : scripts->items)
                        if (script.kind == Json::Kind::String)
                            mod.scripts.push_back((folder.path() / script.text).string());
                if (const Json *dependencies = info.find("dependencies"))
                    for (const Json &dependency : dependencies->items)
                        if (dependency.kind == Json::Kind::String && !dependency.text.empty())
                            mod.dependencies.push_back(dependency.text);
                if (const Json *options = info.find("options"))
                    for (const Json &option : options->items)
                        if (!option.str("patch").empty())
                            mod.options.push_back({option.str("name", option.str("patch")), (folder.path() / option.str("patch")).string()});
                std::string state;
                mod.on = getSetting(lines, "Mods", mod.id, state) && state == "1";
                for (size_t n = 0u; n < mod.options.size(); ++n)
                    mod.options[n].on = getSetting(lines, "Mods", mod.id + ".option" + std::to_string(n + 1u), state) && state == "1";
                for (const std::string &patch : mod.patches)
                    if (!fs::is_regular_file(patch, error))
                        note(mod, "Missing file: " + fs::path(patch).filename().string());
                for (const std::string &script : mod.scripts)
                    if (!fs::is_regular_file(script, error))
                        note(mod, "Missing file: " + fs::path(script).filename().string());
                for (const ModOption &option : mod.options)
                    if (!fs::is_regular_file(option.patch, error))
                        note(mod, "Missing file for the option \"" + option.name + "\": " + fs::path(option.patch).filename().string());
                if (mod.type == "textures" && !fs::is_directory(textureFolder(mod), error))
                    note(mod, "Missing texture folder: " + textureFolder(mod));
                found[mod.id] = std::move(mod);
            }
            std::string order;
            getSetting(lines, "Mods", "Order", order);
            for (size_t at = 0u; at < order.size();)
            {
                const size_t end = std::min(order.find(',', at), order.size());
                if (auto it = found.find(order.substr(at, end - at)); it != found.end())
                {
                    g_mods.push_back(std::move(it->second));
                    found.erase(it);
                }
                at = end + 1u;
            }
            for (auto &[id, mod] : found)
                g_mods.push_back(std::move(mod));
            for (Mod &mod : g_mods)
                if (const std::string why = blocker(mod); !why.empty())
                {
                    if (mod.on)
                        note(mod, "Turned off: " + why);
                    mod.on = false;
                }
        }

        bool saveMods()
        {
            std::vector<std::string> lines = readLines(g_iniPath);
            std::string order, patches, textures;
            std::vector<std::string> watched{g_cheatFile};
            std::vector<godhand::lua::Script> scripts;
            const auto addPatch = [&](const std::string &patch)
            {
                patches += (patches.empty() ? "" : ";") + patch;
                watched.push_back(patch);
            };
            for (const Mod &mod : g_mods)
            {
                order += (order.empty() ? "" : ",") + mod.id;
                setSetting(lines, "Mods", mod.id, mod.on ? "1" : "0");
                for (size_t n = 0u; n < mod.options.size(); ++n)
                    setSetting(lines, "Mods", mod.id + ".option" + std::to_string(n + 1u), mod.options[n].on ? "1" : "0");
                if (!mod.on)
                    continue;
                if (mod.type == "patch")
                    for (const std::string &patch : mod.patches)
                        addPatch(patch);
                else if (mod.type == "script")
                    for (const std::string &script : mod.scripts)
                        scripts.push_back({mod.id, script});
                else
                    textures += (textures.empty() ? "" : ";") + textureFolder(mod);
                for (const ModOption &option : mod.options)
                    if (option.on)
                        addPatch(option.patch);
            }
            setSetting(lines, "Mods", "Order", order);
            setSetting(lines, "Mods", "GODHAND_MODS_PNACH", patches);
            setSetting(lines, "Mods", "GODHAND_MODS_TEXTURES", textures);
            setSetting(lines, "Mods", "GODHAND_MODS_LUA", godhand::lua::joinScripts(scripts));
            godhand::lua::setScripts(scripts); // started and stopped at the next field
            {
                std::lock_guard<std::mutex> lock(g_watchMutex);
                g_watched = std::move(watched); // the watcher reloads the patches within a second
            }
            if (textures != g_liveTextures)
            {
                // shortcut: the variable is read in the ANSI code page, so a texture folder outside it is not found.
                g_liveTextures = textures;
                _putenv_s("GODHAND_MODS_TEXTURES", textures.c_str());
                GSPcsx2Backend::ApplyLiveOptions(); // the renderer reloads its texture folders at its next field
            }
            return writeLines(g_iniPath, lines);
        }

        // On with what it needs; off with what needs it.
        void setOn(Mod &mod, bool on)
        {
            if (mod.on == on)
                return;
            mod.on = on;
            if (on)
            {
                for (const std::string &dependency : mod.dependencies)
                    if (Mod *needed = findMod(dependency); needed && !needed->on)
                    {
                        note(*needed, "Turned on: " + title(mod) + " needs it.");
                        setOn(*needed, true);
                    }
                return;
            }
            for (Mod &other : g_mods)
                if (other.on && std::any_of(other.dependencies.begin(), other.dependencies.end(),
                                            [&](const std::string &dependency) { return findMod(dependency) == &mod; }))
                {
                    note(other, "Turned off: it needs " + title(mod) + ".");
                    setOn(other, false);
                }
        }

        std::string jsonText(const std::string &text)
        {
            std::string out = "\"";
            for (const char c : text)
                if (c == '"' || c == '\\')
                    out += std::string("\\") + c;
                else if (static_cast<unsigned char>(c) >= 0x20u)
                    out += c;
            return out + "\"";
        }

        bool writeText(const fs::path &path, const std::string &text)
        {
            std::ofstream out(path, std::ios::binary);
            out << text;
            return static_cast<bool>(out);
        }

        // Windows' own tar.exe (bsdtar, Windows 10 1803 and later) unpacks a .zip, so the port carries no zip code. It
        // refuses names with "..", strips drive letters and leading slashes, and fails the whole bundle then.
        bool unzip(const fs::path &zip, const fs::path &into, std::string &problem)
        {
            wchar_t system[MAX_PATH] = {};
            GetSystemDirectoryW(system, MAX_PATH);
            const fs::path tar = fs::path(system) / L"tar.exe";
            std::error_code error;
            if (!fs::exists(tar, error))
            {
                problem = "Windows' tar.exe is missing; add the bundle on the launcher's Mods page.";
                return false;
            }
            std::wstring command = L"\"" + tar.wstring() + L"\" -xf \"" + zip.wstring() + L"\" -C \"" + into.wstring() + L"\"";
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION process{};
            if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
            {
                problem = "Could not run tar.exe.";
                return false;
            }
            // shortcut: the game window waits while it unpacks (two minutes at most); a big pack is better pointed at
            // (drop its folder) than bundled.
            const DWORD waited = WaitForSingleObject(process.hProcess, 120000);
            DWORD code = 1;
            if (waited == WAIT_OBJECT_0)
                GetExitCodeProcess(process.hProcess, &code);
            else
                TerminateProcess(process.hProcess, 1);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            if (code != 0)
                problem = waited == WAIT_OBJECT_0 ? "it isn't a .zip that can be read, or it has a file outside its folder."
                                                  : "unpacking took more than two minutes.";
            return code == 0;
        }

        // Every unpacked file is still inside `root` (no links out, no name that tar let through).
        bool insideOnly(const fs::path &root)
        {
            std::error_code error;
            const fs::path base = fs::weakly_canonical(root, error);
            for (fs::recursive_directory_iterator it(root, error), end; !error && it != end; it.increment(error))
            {
                if (it->is_symlink(error))
                    return false;
                const fs::path relative = fs::weakly_canonical(it->path(), error).lexically_relative(base);
                if (relative.empty() || *relative.begin() == "..")
                    return false;
            }
            return !error;
        }

        // A dropped .zip with a mod.json (at its top or in one folder) becomes a folder of its own in mods/. Returns the
        // new mod's id, or empty with `problem` set.
        std::string installZip(const fs::path &zip, std::string &problem)
        {
            const fs::path staging = g_exeDir / "mods-install-tmp";
            std::error_code error;
            fs::remove_all(staging, error);
            fs::create_directories(staging, error);
            const auto fail = [&](std::string why)
            {
                fs::remove_all(staging, error);
                problem = std::move(why);
                return std::string();
            };
            if (!unzip(zip, staging, problem))
                return fail(problem);
            if (!insideOnly(staging))
                return fail("it has a file outside its folder.");
            fs::path top = staging;
            if (!fs::is_regular_file(top / "mod.json", error))
            {
                top.clear();
                for (const fs::directory_entry &entry : fs::directory_iterator(staging, error))
                    if (entry.is_directory(error) && fs::is_regular_file(entry.path() / "mod.json", error))
                    {
                        top = entry.path();
                        break;
                    }
            }
            if (top.empty())
                return fail("it has no mod.json.");
            Json info;
            {
                std::ifstream input(top / "mod.json", std::ios::binary);
                std::stringstream buffer;
                buffer << input.rdbuf();
                const std::string source = buffer.str();
                if (!JsonParser(source).parse(info) || info.kind != Json::Kind::Object)
                    return fail("its mod.json can't be read.");
            }
            if (info.str("type") != "patch" && info.str("type") != "textures" && info.str("type") != "script")
                return fail("its mod.json needs \"type\": \"patch\", \"textures\" or \"script\".");
            if (info.num("api", 1.0) > kModApi)
                return fail("it is made for a newer version of the game (mod format " + std::to_string(static_cast<int>(info.num("api", 1.0))) + ").");
            const std::string id = freeId(info.str("name").empty() ? utf8(zip.stem()) : info.str("name"));
            fs::create_directories(g_modsDir, error);
            fs::rename(top, g_modsDir / id, error);
            if (error)
                return fail("it could not be moved into the mods folder.");
            fs::remove_all(staging, error);
            return id;
        }

        // A dropped .pnach is copied into a folder of its own; a dropped folder becomes a texture mod that points at it
        // (packs are gigabytes). As the launcher's Add patch file and Add texture pack.
        std::string installPatch(const fs::path &file, std::string &problem)
        {
            std::string first;
            {
                std::ifstream input(file, std::ios::binary);
                for (std::string line; first.empty() && std::getline(input, line);)
                    if (const size_t at = line.find_first_not_of(" \t"); at != std::string::npos && line.compare(at, 2, "//") == 0)
                    {
                        const size_t text = line.find_first_not_of("/ \t", at);
                        first = text == std::string::npos ? std::string() : line.substr(text);
                        while (!first.empty() && (first.back() == '\r' || first.back() == ' '))
                            first.pop_back();
                    }
            }
            const std::string id = freeId(utf8(file.stem()));
            std::error_code error;
            fs::create_directories(g_modsDir / id, error);
            if (!error)
                fs::copy_file(file, g_modsDir / id / file.filename(), error);
            const std::string json = "{\"name\": " + jsonText(utf8(file.stem())) + ", \"version\": \"\", \"author\": \"\", \"description\": " +
                                     jsonText(first.empty() ? "PCSX2 patch codes." : first) + ", \"type\": \"patch\", \"patches\": [" +
                                     jsonText(utf8(file.filename())) + "]}\n";
            if (error || !writeText(g_modsDir / id / "mod.json", json))
            {
                fs::remove_all(g_modsDir / id, error);
                problem = "it could not be copied into the mods folder.";
                return {};
            }
            return id;
        }

        std::string installFolder(const fs::path &folder, std::string &problem)
        {
            const std::string id = freeId(utf8(folder.filename()));
            std::error_code error;
            fs::create_directories(g_modsDir / id, error);
            const std::string json = "{\"name\": " + jsonText(utf8(folder.filename())) + ", \"version\": \"\", \"author\": \"\", \"description\": " +
                                     jsonText("Replacement textures from " + utf8(folder) + ".") + ", \"type\": \"textures\", \"path\": " +
                                     jsonText(utf8(folder)) + "}\n";
            if (error || !writeText(g_modsDir / id / "mod.json", json))
            {
                fs::remove_all(g_modsDir / id, error);
                problem = "its mod could not be written in the mods folder.";
                return {};
            }
            return id;
        }

        // Window thread, under the menu's lock: what was dropped on the game window.
        void installDropped(const std::vector<std::string> &paths)
        {
            g_installLog.clear();
            for (const std::string &text : paths)
            {
                const fs::path path = utf8Path(text);
                std::string extension = utf8(path.extension());
                std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                const std::string name = utf8(path.filename());
                std::error_code error;
                std::string problem, id;
                if (fs::is_directory(path, error))
                    id = installFolder(path, problem);
                else if (extension == ".zip")
                    id = installZip(path, problem);
                else if (extension == ".pnach")
                    id = installPatch(path, problem);
                else
                    problem = "only a mod bundle (.zip), a patch file (.pnach) or a texture folder can be installed.";
                if (id.empty())
                {
                    g_installLog.push_back(name + " - not installed: " + problem);
                    GH_INFO(Game, "mods: " << name << " not installed: " << problem);
                    continue;
                }
                loadMods(); // the new folder is read like any other, and goes last in the order
                if (Mod *mod = findMod(id))
                {
                    note(*mod, "Installed from " + name + ".");
                    const std::string why = blocker(*mod);
                    if (why.empty())
                        setOn(*mod, true);
                    else
                        note(*mod, why);
                    g_installLog.push_back(name + " - installed as \"" + title(*mod) + "\"" + (mod->on ? " and turned on." : ", left off."));
                }
                g_saveFailed = !saveMods();
            }
        }

        void drawMods(const Pcsx2GsUi *ui)
        {
            if (g_saveFailed)
                ui->text_colored(0xFF5050FFu, "Could not save your settings. Check that leveldie.ini isn't read-only.");
            ui->text_disabled("A mod turns on or off at once. To install one, drop a mod bundle (.zip), a patch file (.pnach) "
                              "or a texture folder on the game window. The order and removing are on the launcher's Mods page.");
            if (ui->button("Reload mods"))
            {
                loadMods(); // a mod added or changed by hand while the game runs
                g_saveFailed = !saveMods();
                g_installLog.assign(1u, "Reloaded: " + std::to_string(g_mods.size()) + (g_mods.size() == 1u ? " mod." : " mods."));
            }
            for (const std::string &line : g_installLog)
                ui->text_wrapped(line.c_str());
            ui->separator();
            if (g_mods.empty())
            {
                ui->text_wrapped("No mods are installed.");
                return;
            }
            if (ui->begin_child("##mods", 0.0f, 0.0f))
            {
                int id = 0;
                for (Mod &mod : g_mods)
                {
                    ui->push_id(++id);
                    const std::string why = blocker(mod);
                    int on = mod.on ? 1 : 0;
                    const std::string heading = title(mod) + (mod.version.empty() ? "" : "  " + mod.version);
                    ui->begin_disabled(why.empty() ? 0 : 1);
                    if (ui->checkbox(heading.c_str(), &on))
                    {
                        setOn(mod, on != 0);
                        g_saveFailed = !saveMods();
                    }
                    ui->end_disabled();
                    const std::string about = mod.author + (mod.author.empty() || mod.description.empty() ? "" : " - ") + mod.description;
                    if (!about.empty())
                        ui->text_disabled(about.c_str());
                    std::string kind = mod.type == "patch" ? "Patch codes" : mod.type == "script" ? "Lua script" : "Replacement textures";
                    for (size_t n = 0u; n < mod.dependencies.size(); ++n)
                        kind += (n == 0u ? ". Needs: " : ", ") + mod.dependencies[n];
                    ui->text_disabled(kind.c_str());
                    if (!why.empty())
                        ui->text_colored(0xFF5050FFu, why.c_str());
                    if (!mod.options.empty())
                    {
                        ui->indent();
                        ui->begin_disabled(mod.on ? 0 : 1);
                        for (ModOption &option : mod.options)
                        {
                            int value = option.on ? 1 : 0;
                            if (ui->checkbox(option.name.c_str(), &value))
                            {
                                option.on = value != 0;
                                g_saveFailed = !saveMods();
                            }
                        }
                        ui->end_disabled();
                        ui->unindent();
                    }
                    // Its log: the last few lines.
                    for (size_t n = mod.log.size() > 3u ? mod.log.size() - 3u : 0u; n < mod.log.size(); ++n)
                        ui->text_colored(0xFF3AB2E8u, mod.log[n].c_str());
                    if (mod.type == "script") // what its scripts logged (game.log, print, start, stop, errors)
                    {
                        const std::vector<std::string> lines = godhand::lua::log(mod.id);
                        for (size_t n = lines.size() > 4u ? lines.size() - 4u : 0u; n < lines.size(); ++n)
                            ui->text_disabled(lines[n].c_str());
                    }
                    ui->spacing();
                    ui->pop_id();
                }
            }
            ui->end_child();
        }

        // The Saves tab (the launcher's Saves page in the game): what is on the cards and when each last changed, Back up
        // now (the whole memcards folder copied to save_backups/<date time> by hand/memcards, named as the launcher
        // names it) and the backups. Restore and import stay in the launcher: the game has the cards open. The game is
        // paused while the menu is open, so a backup made here is not taken in the middle of a save.
        // GODHAND_MENU_SAVES=0 leaves the tab out.
        struct SaveRow
        {
            std::string name, when;
        };
        fs::path g_cardsDir, g_backupsDir, g_logsDir;
        std::vector<SaveRow> g_saveRows, g_backupRows;
        std::chrono::steady_clock::time_point g_savesRead{};
        std::string g_savesNote;

        std::string localTime(fs::file_time_type stamp)
        {
            const std::time_t time = std::chrono::system_clock::to_time_t(std::chrono::clock_cast<std::chrono::system_clock>(stamp));
            std::tm local{};
            localtime_s(&local, &time);
            char text[32];
            std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &local);
            return text;
        }

        void readSaves()
        {
            std::vector<std::pair<fs::file_time_type, SaveRow>> saves;
            std::error_code error;
            for (const fs::directory_entry &entry : fs::directory_iterator(g_cardsDir, error))
                if (entry.is_regular_file(error) && entry.path().extension() == ".ps2") // a card image left from another setup
                    saves.push_back({entry.last_write_time(error), {entry.path().filename().string() + " (card image, not used)", localTime(entry.last_write_time(error))}});
            for (const char *card : {"mc0", "mc1"})
                for (const fs::directory_entry &entry : fs::directory_iterator(g_cardsDir / card, error))
                    if (entry.is_directory(error))
                        saves.push_back({entry.last_write_time(error), {std::string(card) + "/" + entry.path().filename().string(), localTime(entry.last_write_time(error))}});
            std::sort(saves.begin(), saves.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            g_saveRows.clear();
            for (auto &[stamp, row] : saves)
                g_saveRows.push_back(std::move(row));
            g_backupRows.clear();
            for (const fs::directory_entry &entry : fs::directory_iterator(g_backupsDir, error))
                if (fs::is_directory(entry.path() / "memcards", error))
                    g_backupRows.push_back({entry.path().filename().string(), {}});
            std::sort(g_backupRows.begin(), g_backupRows.end(), [](const SaveRow &a, const SaveRow &b) { return a.name > b.name; });
            g_savesRead = std::chrono::steady_clock::now();
        }

        std::string backUp()
        {
            std::error_code error;
            if (!fs::is_directory(g_cardsDir, error))
                return "There are no saves yet.";
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            char stamp[32];
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H-%M-%S", &local);
            fs::path folder = g_backupsDir / (std::string(stamp) + " by hand");
            for (int n = 2; fs::exists(folder, error); ++n) // the number before the reason, as the launcher does
                folder = g_backupsDir / (std::string(stamp) + "-" + std::to_string(n) + " by hand");
            fs::create_directories(folder, error);
            if (!error)
                fs::copy(g_cardsDir, folder / "memcards", fs::copy_options::recursive, error);
            if (error)
            {
                const std::string why = error.message();
                fs::remove_all(folder, error);
                return "Could not back up: " + why;
            }
            GH_INFO(Game, "saves: backed up to " << folder.string());
            return "Backed up to " + folder.filename().string() + ".";
        }

        void openFolder(const fs::path &folder)
        {
            std::error_code error;
            fs::create_directories(folder, error);
            ShellExecuteW(nullptr, L"open", folder.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }

        void drawSaves(const Pcsx2GsUi *ui)
        {
            if (std::chrono::steady_clock::now() - g_savesRead > std::chrono::seconds(2))
                readSaves();
            ui->text_disabled("Your saves and their backups. To restore a backup or import saves, close the game and use the "
                              "launcher's Saves page (the game keeps the memory cards open).");
            if (ui->button("Back up now"))
            {
                g_savesNote = backUp();
                readSaves();
            }
            ui->same_line();
            if (ui->button("Open backups folder"))
                openFolder(g_backupsDir);
            if (!g_savesNote.empty())
                ui->text_wrapped(g_savesNote.c_str());
            if (ui->begin_child("##saves", 0.0f, 0.0f))
            {
                ui->separator_text("On the memory cards, newest first");
                if (g_saveRows.empty())
                    ui->text_disabled("No saves yet.");
                for (const SaveRow &row : g_saveRows)
                {
                    ui->text(row.name.c_str());
                    ui->same_line();
                    ui->text_disabled(row.when.c_str());
                }
                ui->separator_text("Backups, newest first");
                if (g_backupRows.empty())
                    ui->text_disabled("No backups yet. The launcher makes one each time it starts the game.");
                for (const SaveRow &row : g_backupRows)
                    ui->text(row.name.c_str());
            }
            ui->end_child();
        }

        // The Debug tab: the FPS counter's numbers, its switch (the Display tab's "Show the FPS counter", live), a patch
        // reload and the logs folder, and the keys. GODHAND_MENU_DEBUG=0 leaves the tab out.
        void drawDebug(const Pcsx2GsUi *ui)
        {
            unsigned serial = 0u;
            const std::string line = ps2_host_display::fpsLine(serial);
            ui->separator_text("Performance");
            ui->text(line.empty() ? "Measuring..." : line.c_str());
            ui->text_disabled("Updated once a second. The game is paused while this menu is open, so its numbers read low "
                              "here; turn on the counter to watch them while playing.");
            if (const auto it = g_items.find("show_fps"); it != g_items.end())
            {
                int on = g_values["show_fps"] == "1" ? 1 : 0;
                if (ui->checkbox("Show the FPS counter while playing", &on))
                    change(*it->second, on ? "1" : "0");
            }
            ui->separator_text("Tools");
            if (ui->button("Reload patches"))
                ps2x::pnach::requestReload();
            ui->same_line();
            if (ui->button("Open logs folder"))
                openFolder(g_logsDir);
            ui->separator_text("Keys");
            ui->text_disabled("F1 or F2: this menu. F3: FPS counter. F4: reload patches. F5 and F9: quick save and load a "
                              "state. F8: graphics debug capture. F11: full screen or window.");
        }

        fs::path findSettingsList(const fs::path &exeDir)
        {
            if (fs::exists(exeDir / "settings.json"))
                return exeDir / "settings.json";
            for (fs::path folder = exeDir; folder.has_relative_path(); folder = folder.parent_path())
                if (fs::exists(folder / "tools" / "launcher" / "settings.json"))
                    return folder / "tools" / "launcher" / "settings.json";
            return {};
        }
    }

    void installModMenu(const std::filesystem::path &exeDir)
    {
        if (const char *off = std::getenv("GODHAND_MOD_MENU"); off && *off == '0')
            return;
        const fs::path list = findSettingsList(exeDir);
        if (list.empty() || !loadPages(list))
        {
            GH_INFO(Game, "mod menu off: tools/launcher/settings.json was not found or could not be read");
            return;
        }
        g_iniPath = exeDir / "leveldie.ini";
        g_pnachPath = exeDir / "cheats.pnach";
        loadValues();
        // Custom values the list doesn't have stay shown as they are, as in the launcher.
        for (Page &page : g_pages)
            for (Item &item : page.items)
            {
                const std::string &value = g_values[item.id];
                if (!item.options.empty() && std::none_of(item.options.begin(), item.options.end(), [&](const Option &option)
                                                          { return option.value == value; }))
                    item.options.push_back({"Custom (" + value + ")", value, {}});
                for (const Option &option : item.options)
                    item.labels.push_back(option.label.c_str());
            }
        const char *pause = std::getenv("GODHAND_MENU_PAUSE");
        const bool paused = !(pause && *pause == '0');
        ps2x::menu::setTitle("LEVEL DIE", paused ? "Paused" : "The game keeps running");
        for (const Page &page : g_pages)
            ps2x::menu::addPanel(page.title, [&page](const Pcsx2GsUi *ui) { drawPage(ui, page); }, {}, page.subtitle);
        ps2x::menu::addControlsPanel();
        g_exeDir = exeDir;
        g_modsDir = exeDir / "mods";
        if (const char *textures = std::getenv("GODHAND_MODS_TEXTURES"))
            g_liveTextures = textures;
        loadMods();
        ps2x::menu::addPanel("Mods", [](const Pcsx2GsUi *ui) { drawMods(ui); }, {}, "Added mods: on, off and their own options. Drop a .zip, a patch or a texture folder on the window to add one");
        ps2x::menu::onFilesDropped([](const std::vector<std::string> &paths) { installDropped(paths); });
        const auto tabOn = [](const char *variable) { const char *value = std::getenv(variable); return !(value && *value == '0'); };
        // The cards the game uses (main.cpp: GODHAND_MC_DIR, else memcards beside the game); backups beside them, as
        // the launcher keeps them for each profile.
        const char *cards = std::getenv("GODHAND_MC_DIR");
        g_cardsDir = cards && *cards ? fs::path(cards) : exeDir / "memcards";
        g_backupsDir = g_cardsDir.parent_path() / "save_backups";
        g_logsDir = exeDir / "logs";
        if (tabOn("GODHAND_MENU_SAVES"))
            ps2x::menu::addPanel("Saves", [](const Pcsx2GsUi *ui) { drawSaves(ui); }, {}, "Your memory cards and their backups");
        if (tabOn("GODHAND_MENU_DEBUG"))
            ps2x::menu::addPanel("Debug", [](const Pcsx2GsUi *ui) { drawDebug(ui); }, {}, "What the game is doing");
        g_cheatFile = g_pnachPath.string();
        // With no cheats on, PS2X_PNACH is "none", which stops the watcher, and a cheat turned on here would do nothing.
        _putenv_s("PS2X_PNACH", g_cheatFile.c_str());
        // The mods' patch files too (GODHAND_MODS_PNACH): a reload of the cheats would leave them out otherwise.
        std::vector<std::string> watched{g_cheatFile};
        if (const char *mods = std::getenv("GODHAND_MODS_PNACH"))
            for (std::string list = mods; !list.empty();)
            {
                const size_t end = std::min(list.find(';'), list.size());
                if (end > 0u)
                    watched.push_back(list.substr(0u, end));
                list = end < list.size() ? list.substr(end + 1u) : std::string();
            }
        _putenv_s("PS2X_PNACH", [&] { std::string all; for (const std::string &f : watched) all += (all.empty() ? "" : ";") + f; return all; }().c_str());
        g_watched = std::move(watched);
        ps2x::pnach::watch([] {
            std::lock_guard<std::mutex> lock(g_watchMutex);
            return g_watched; // the Mods tab changes it
        });
    }
#else
    void installModMenu(const std::filesystem::path &) {}
#endif
}
