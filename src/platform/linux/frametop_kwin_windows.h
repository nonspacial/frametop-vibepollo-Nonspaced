/**
 * @file src/platform/linux/frametop_kwin_windows.h
 * @brief KWin's windows for Frametop's desk layout (frametop_window_return.h): the one-shot KWin
 *        script that lists them or moves them back, and the words that carry a move from the host
 *        to that script's runner (vibepollo-app-focus --kwin-windows, in the desktop session; the
 *        session broker's "kwin-windows" for the machine service).
 *
 * A move travels as one argument, "ID|OUTPUT|X|Y|W|H|OUTPUT|X|Y|W|H|F|M|T" (where the window is now,
 * where it goes, and its state now: full-screen 0 or 1, maximise mode 0 to 3, tiled 0 or 1): KWin's internalId ({8-4-4-4-12} hex), connector names (letters, digits, '-' and
 * '_') and integers, each checked on both sides, so nothing the host sends is ever code in the
 * script; the script gets them back as JSON.
 */
#pragma once

#include "packaging/linux/vibepollo-session-protocol.h"
#include "src/frametop_window_return.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace frametop_kwin_windows {
  using frametop_monitors::window_move_t;
  using frametop_monitors::window_t;

  /// At most this many moves go in one run, each word at most max_word long (the broker's
  /// argument list is bounded, and it checks both).
  inline constexpr std::size_t max_moves = VIBEPOLLO_SESSION_KWIN_WINDOWS_MAX_MOVES;
  inline constexpr std::size_t max_word = VIBEPOLLO_SESSION_KWIN_WINDOWS_MAX_WORD;
  /// Coordinates and sizes are within this, either way (KDE's logical units).
  inline constexpr int max_coordinate = 1 << 20;

  /// KWin's internalId as its script reads it: "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}".
  inline bool window_id(std::string_view id) {
    if (id.size() != 38 || id.front() != '{' || id.back() != '}') return false;
    for (std::size_t i = 1; i < 37; ++i) {
      const bool dash = i == 9 || i == 14 || i == 19 || i == 24;
      const auto c = static_cast<unsigned char>(id[i]);
      if (dash ? c != '-' : !std::isxdigit(c)) return false;
    }
    return true;
  }

  /// A connector name ("DP-2", "HDMI-A-1", "Virtual-1").
  inline bool output_name(std::string_view name) {
    return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
    });
  }

  /// A window place the script can be given or trusted with: a known id and output, a place on it
  /// within range, and a size.
  inline bool sane(const window_t &w) {
    const auto in_range = [](int v) {
      return v > -max_coordinate && v < max_coordinate;
    };
    return window_id(w.id) && output_name(w.output) && in_range(w.x) && in_range(w.y) && w.width > 0 &&
           w.width < max_coordinate && w.height > 0 && w.height < max_coordinate;
  }

  /// The argument for one move ("" when either end isn't sane, or they aren't the same window).
  inline std::string move_argument(const window_move_t &move) {
    if (!sane(move.from) || !sane(move.to) || move.from.id != move.to.id) return {};
    const auto place = [](const window_t &w) {
      return w.output + "|" + std::to_string(w.x) + "|" + std::to_string(w.y) + "|" + std::to_string(w.width) + "|" +
             std::to_string(w.height);
    };
    const auto &f = move.from;
    if (f.maximize < 0 || f.maximize > 3) return {};
    return f.id + "|" + place(f) + "|" + place(move.to) + (f.full_screen ? "|1|" : "|0|") + std::to_string(f.maximize) +
           (f.tiled ? "|1" : "|0");
  }

  /// The move an argument carries, or nullopt for anything else.
  inline std::optional<window_move_t> parse_move(std::string_view argument) {
    if (argument.size() > max_word) return std::nullopt;
    std::vector<std::string_view> parts;
    while (true) {
      const auto bar = argument.find('|');
      parts.push_back(argument.substr(0, bar));
      if (bar == std::string_view::npos) break;
      argument.remove_prefix(bar + 1);
    }
    const auto flag = [](std::string_view text) {
      return text == "0" || text == "1";
    };
    if (parts.size() != 14 || !flag(parts[11]) || !flag(parts[13]) || parts[12].size() != 1 || parts[12][0] < '0' ||
        parts[12][0] > '3') {
      return std::nullopt;
    }
    const auto number = [](std::string_view text, int &out) {
      if (text.empty() || text.size() > 8) return false;
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
      return error == std::errc {} && end == text.data() + text.size();
    };
    window_move_t move;
    move.from.id = move.to.id = std::string {parts[0]};
    move.from.output = std::string {parts[1]};
    move.to.output = std::string {parts[6]};
    if (!number(parts[2], move.from.x) || !number(parts[3], move.from.y) || !number(parts[4], move.from.width) ||
        !number(parts[5], move.from.height) || !number(parts[7], move.to.x) || !number(parts[8], move.to.y) ||
        !number(parts[9], move.to.width) || !number(parts[10], move.to.height)) {
      return std::nullopt;
    }
    if (!sane(move.from) || !sane(move.to)) return std::nullopt;
    move.from.full_screen = parts[11] == "1";
    move.from.maximize = parts[12][0] - '0';
    move.from.tiled = parts[13] == "1";
    return move;
  }

  inline nlohmann::json to_json(const window_t &w) {
    return {{"output", w.output}, {"x", w.x}, {"y", w.y}, {"width", w.width}, {"height", w.height},
            {"full_screen", w.full_screen}, {"maximize", w.maximize}, {"tiled", w.tiled}};
  }

  /// One window of the script's answer, or nullopt.
  inline std::optional<window_t> window_from_json(const nlohmann::json &value) {
    if (!value.is_object()) return std::nullopt;
    for (const auto *key : {"id", "output"}) {
      if (!value.contains(key) || !value[key].is_string()) return std::nullopt;
    }
    for (const auto *key : {"x", "y", "width", "height"}) {
      if (!value.contains(key) || !value[key].is_number_integer()) return std::nullopt;
    }
    const auto in_int = [](const nlohmann::json &n) {
      const auto v = n.get<long long>();
      return v > -max_coordinate && v < max_coordinate;
    };
    if (!in_int(value["x"]) || !in_int(value["y"]) || !in_int(value["width"]) || !in_int(value["height"])) return std::nullopt;
    for (const auto *key : {"full_screen", "tiled"}) {
      if (value.contains(key) && !value[key].is_boolean()) return std::nullopt;
    }
    if (value.contains("maximize") &&
        (!value["maximize"].is_number_integer() || value["maximize"].get<long long>() < 0 || value["maximize"].get<long long>() > 3)) {
      return std::nullopt;
    }
    window_t w {value["id"].get<std::string>(), value["output"].get<std::string>(), value["x"].get<int>(), value["y"].get<int>(),
                value["width"].get<int>(), value["height"].get<int>(),
                value.value("full_screen", false), value.value("maximize", 0), value.value("tiled", false)};
    if (!sane(w)) return std::nullopt;
    return w;
  }

  /// The windows in the script's answer ({"windows": [...]}); one that isn't sane (a size of 0, an
  /// id KWin didn't give) is left out. nullopt when it isn't the script's answer.
  inline std::optional<std::vector<window_t>> windows_from_json(const nlohmann::json &answer) {
    if (!answer.is_object() || !answer.contains("windows") || !answer["windows"].is_array()) return std::nullopt;
    std::vector<window_t> out;
    for (const auto &value : answer["windows"]) {
      if (auto w = window_from_json(value)) out.push_back(std::move(*w));
    }
    return out;
  }

  /// Whether `answer` is the script's: {"windows": [...], "moved": [ids], "skipped": [ids]}.
  inline bool script_answer(const nlohmann::json &answer) {
    if (!answer.is_object()) return false;
    for (const auto *key : {"windows", "moved", "skipped"}) {
      if (!answer.contains(key) || !answer[key].is_array()) return false;
    }
    for (const auto *key : {"moved", "skipped"}) {
      if (!std::all_of(answer[key].begin(), answer[key].end(), [](const nlohmann::json &id) {
            return id.is_string();
          })) {
        return false;
      }
    }
    return true;
  }

  /// The script: lists the windows (no `moves`), or moves each of `moves` that is still where its
  /// `from` says to its `to`, then reports to `destination`'s /Focus Result (as managed focus).
  /// A window is a managed normal window, dialog or utility on an output. Its place is its frame
  /// geometry from its output's top left. A maximised, full-screen or tiled window is sent to the
  /// output (KWin fits it there, and carries its transients along: so only when each of those goes
  /// back too); any other is given its geometry on it, which moves it alone.
  inline std::string script(const std::optional<std::vector<window_move_t>> &moves, const std::string &destination) {
    nlohmann::json request = nlohmann::json::object();
    if (moves) {
      request["moves"] = nlohmann::json::array();
      for (const auto &m : *moves) {
        request["moves"].push_back({{"id", m.from.id}, {"from", to_json(m.from)}, {"to", to_json(m.to)}});
      }
    }
    // ensure_ascii: nothing but ASCII reaches the script's source.
    return "var request=" + request.dump(-1, ' ', true) + R"JS(;
var result={windows:[],moved:[],skipped:[]};
function eligible(w){return !!w&&!w.deleted&&!!w.managed&&(!!w.normalWindow||!!w.dialog||!!w.utility)&&!!w.output;}
function place(w){var o=w.output.geometry,g=w.frameGeometry;return {id:String(w.internalId),output:String(w.output.name),x:Math.round(g.x-o.x),y:Math.round(g.y-o.y),width:Math.round(g.width),height:Math.round(g.height),full_screen:!!w.fullScreen,maximize:w.maximizeMode===undefined?0:Number(w.maximizeMode),tiled:!!w.tile};}
function near(a,b){return a.output===b.output&&Math.abs(a.x-b.x)<=1&&Math.abs(a.y-b.y)<=1&&Math.abs(a.width-b.width)<=1&&Math.abs(a.height-b.height)<=1;}
// Where it was read, each part of its state too (full-screen, maximise mode, tiled).
function still(w,from){var p=place(w);return near(p,from)&&p.full_screen===!!from.full_screen&&p.maximize===Number(from.maximize||0)&&p.tiled===!!from.tiled;}
function fitted(w){return !!w.fullScreen||(w.maximizeMode!==undefined&&Number(w.maximizeMode)!==0)||!!w.tile;}
var windows=workspace.windowList();
if(!request.moves){
  for(var i=0;i<windows.length;i++){if(eligible(windows[i]))result.windows.push(place(windows[i]));}
}else{
  var outputs={},screens=workspace.screens||[];
  for(var s=0;s<screens.length;s++)outputs[String(screens[s].name)]=screens[s];
  function find(id){for(var k=0;k<windows.length;k++){if(eligible(windows[k])&&String(windows[k].internalId)===id)return windows[k];}return null;}
  // Every window sending w to an output could carry along (KWin's Window::sendToOutput: its
  // transients list, recursively). Scripts see neither that list nor X11 groups (which can span
  // processes), so it's over-counted: each window transient for one carried, and every X11 group
  // transient (transient, transientFor null) anywhere, with theirs.
  function carried(w){
    var set=[w],grew=true;
    for(var g=0;g<windows.length;g++){var x=windows[g];if(x&&!x.deleted&&x!==w&&!!x.transient&&!x.transientFor)set.push(x);}
    while(grew){grew=false;
      for(var k=0;k<windows.length;k++){var t=windows[k];
        if(!t||t.deleted||set.indexOf(t)>=0||!t.transientFor)continue;
        if(set.indexOf(t.transientFor)>=0){set.push(t);grew=true;}
      }
    }
    return set.slice(1);
  }
  // 1. Each move checked against the windows as they are, before any is moved: still where KWin
  // left it, its output there, and able to go (a fitted one across screens only: KWin keeps a
  // full-screen window from moving within its own).
  var ready=[];
  for(var j=0;j<request.moves.length;j++){
    var m=request.moves[j],w=find(m.id),out=w&&outputs.hasOwnProperty(m.to.output)?outputs[m.to.output]:null;
    if(w&&out&&w.moveableAcrossScreens&&(fitted(w)||w.moveable)&&still(w,m.from))ready.push({m:m,w:w,out:out});
    else result.skipped.push(m.id);
  }
  function going(t){for(var r=0;r<ready.length;r++){if(ready[r].w===t)return true;}return false;}
  // 2. KWin carries a fitted window's transients along to its output: it goes only when each of
  // them goes back too (one its user moved stays where they put it).
  var sent=[],placed=[];
  for(var r=0;r<ready.length;r++){
    var e=ready[r],alone=true;
    if(!fitted(e.w)){placed.push(e);continue;}
    var along=carried(e.w);
    for(var k=0;k<along.length;k++){if(!going(along[k])){alone=false;break;}}
    if(alone)sent.push(e);else result.skipped.push(e.m.id);
  }
  // 3. The fitted ones first, then each other one given its geometry (its own move only).
  for(var a=0;a<sent.length;a++){try{workspace.sendClientToScreen(sent[a].w,sent[a].out);}catch(x){}}
  for(var b=0;b<placed.length;b++){
    var pm=placed[b].m,pw=placed[b].w,o=placed[b].out.geometry,want={x:o.x+pm.to.x,y:o.y+pm.to.y,width:pm.to.width,height:pm.to.height};
    try{var g=pw.frameGeometry;g.x=want.x;g.y=want.y;g.width=want.width;g.height=want.height;pw.frameGeometry=g;
      if(!near(place(pw),pm.to))pw.frameGeometry=want;}catch(x){}
  }
  for(var c=0;c<sent.length;c++)(String(sent[c].w.output.name)===sent[c].m.to.output?result.moved:result.skipped).push(sent[c].m.id);
  for(var d=0;d<placed.length;d++)(near(place(placed[d].w),placed[d].m.to)?result.moved:result.skipped).push(placed[d].m.id);
}
callDBus()JS" + nlohmann::json(destination).dump(-1, ' ', true) + ",'/Focus','dev.vibepollo.Focus','Result',JSON.stringify(result));";
  }
}  // namespace frametop_kwin_windows
