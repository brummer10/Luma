/*
 * SessionTest.cpp - headless test of Json.h and Session.h
 *
 * build (from the repository root):
 *   g++ -std=c++17 -O1 -g -Wall -Wextra -ILuma LumaHost/tests/SessionTest.cpp -o /tmp/session_test && /tmp/session_test
 */

#include <cstdio>
#include <fstream>

#include "Session.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; \
    fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool parse(const std::string& t, Json& j) { std::string e; return Json::parse(t, j, e); }

int main() {
    /*--- parser: valid input ------------------------------------------------*/
    {
        Json j;
        CHECK(parse(R"({"a": 1, "b": [true, false, null, "x"], "c": {"d": -2.5e1}})", j));
        CHECK(j.get_num("a") == 1);
        CHECK(j.find("b")->items().size() == 4);
        CHECK(j.find("b")->items()[0].boolean() && !j.find("b")->items()[1].boolean());
        CHECK(j.find("b")->items()[2].is_null());
        CHECK(j.find("c")->get_num("d") == -25.0);
        CHECK(j.get_num("missing", 7) == 7 && j.get_str("missing", "z") == "z");
        CHECK(parse("  [ ]  ", j) && j.is_array() && j.items().empty());
        CHECK(parse("{}", j) && j.is_object());
    }

    /*--- strings: escapes and unicode ----------------------------------------*/
    {
        Json j;
        CHECK(parse(R"("a\"b\\c\/d\n\t\u00e4\u20ac\ud83d\ude00")", j));
        CHECK(j.str() == "a\"b\\c/d\n\t\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80");
        // a round trip keeps arbitrary text, also control characters and utf-8
        std::string odd = std::string("line1\nline2\t\"quoted\" \\ back \x01 \xC3\xA4 ") + "'single'";
        Json o = Json::object();
        o.set("s", odd);
        Json back;
        CHECK(parse(o.dump(), back));
        CHECK(back.get_str("s") == odd);
        CHECK(parse(o.dump(0), back) && back.get_str("s") == odd);   // compact too
    }

    /*--- numbers ------------------------------------------------------------*/
    {
        Json o = Json::object();
        o.set("int", 42).set("neg", -7).set("frac", 0.1234567).set("big", 123456789012.0);
        Json back;
        CHECK(parse(o.dump(), back));
        CHECK(back.get_num("int") == 42 && back.get_num("neg") == -7);
        CHECK(std::fabs(back.get_num("frac") - 0.1234567) < 1e-9);
        CHECK(back.get_num("big") == 123456789012.0);
        CHECK(o.dump().find("42.") == std::string::npos);            // integers have no decimals
    }

    /*--- invalid input is rejected, never crashes ---------------------------*/
    {
        const char* bad[] = {
            "", "{", "[1,", "{\"a\"}", "{\"a\":}", "{a:1}", "[1 2]", "tru", "nul", "\"abc",
            "\"\\x\"", "\"\\u12\"", "\"\\ud800\"", "\"\\udc00\"", "01x", "-", "{\"a\":1,}",
            "[1,]", "{} x", "[\"a\nb\"]", "\x01", "[[[[",
        };
        for (const char* t : bad) { Json j; std::string e; CHECK(!Json::parse(t, j, e)); CHECK(!e.empty()); }
        // very deep nesting must fail cleanly (no stack overflow)
        std::string deep(100000, '[');
        Json j; std::string e;
        CHECK(!Json::parse(deep, j, e));
    }

    /*--- key order and replace ---------------------------------------------*/
    {
        Json o = Json::object();
        o.set("z", 1).set("a", 2).set("z", 3);
        CHECK(o.members().size() == 2 && o.members()[0].first == "z" && o.get_num("z") == 3);
    }

    /*--- session round trip -------------------------------------------------*/
    SessionData d;
    d.engine = "internal";
    d.plugins.push_back({"http://example.org/amp", "Amp \"One\"", "plugins/Amp_One", true});
    d.plugins.push_back({"urn:other", "Other-01", "plugins/Other-01", false});
    d.links.push_back({"system:capture_1", "Amp \"One\":in"});
    d.links.push_back({"Amp \"One\":out", "system:playback_1"});
    d.patchbay.open = true;
    d.patchbay.show_all = true;
    d.patchbay.auto_fit = false;
    d.patchbay.zoom = 1.75;
    d.patchbay.x = -120.5;
    d.patchbay.y = 33;
    d.patchbay.nodes["Amp \"One\""] = {247.25, 52};
    {
        SessionData back; std::string err; Json j;
        CHECK(parse(session_to_json(d).dump(), j));
        CHECK(session_from_json(j, back, err));
        CHECK(back.engine == "internal");
        CHECK(back.plugins.size() == 2 && back.plugins[0].name == "Amp \"One\"" && !back.plugins[1].gui);
        CHECK(back.plugins[1].state == "plugins/Other-01");
        CHECK(back.links.size() == 2 && back.links[1].in == "system:playback_1");
        CHECK(back.patchbay.open && back.patchbay.show_all && !back.patchbay.auto_fit);
        CHECK(back.patchbay.zoom == 1.75 && back.patchbay.x == -120.5 && back.patchbay.y == 33);
        CHECK(back.patchbay.nodes.size() == 1 && back.patchbay.nodes["Amp \"One\""].first == 247.25);
    }

    /*--- window geometry ----------------------------------------------------*/
    {
        SessionData g;
        g.plugins.push_back({"urn:a", "A", "plugins/A", true});
        g.plugins.push_back({"urn:b", "B", "plugins/B", false});
        g.plugins[0].has_window = true;
        g.plugins[0].win_x = -20; g.plugins[0].win_y = 130;
        g.plugins[0].win_w = 640; g.plugins[0].win_h = 480;
        SessionData back; std::string err; Json j;
        CHECK(parse(session_to_json(g).dump(), j));
        CHECK(session_from_json(j, back, err));
        CHECK(back.plugins[0].has_window && back.plugins[0].win_x == -20 && back.plugins[0].win_y == 130);
        CHECK(back.plugins[0].win_w == 640 && back.plugins[0].win_h == 480);
        CHECK(!back.plugins[1].has_window);        // not known: nothing written

        // sessions from before the geometry was saved, and values that can't be used
        const char* bad[] = {
            "{\"luma_session\":1,\"plugins\":[{\"uri\":\"u\",\"gui\":true}]}",
            "{\"luma_session\":1,\"plugins\":[{\"uri\":\"u\",\"window\":{\"x\":1,\"y\":1,\"w\":0,\"h\":300}}]}",
            "{\"luma_session\":1,\"plugins\":[{\"uri\":\"u\",\"window\":{\"x\":1,\"y\":1,\"w\":300,\"h\":99999}}]}",
            "{\"luma_session\":1,\"plugins\":[{\"uri\":\"u\",\"window\":{\"x\":1e9,\"y\":1,\"w\":300,\"h\":300}}]}",
            "{\"luma_session\":1,\"plugins\":[{\"uri\":\"u\",\"window\":5}]}",
        };
        for (const char* b : bad) {
            SessionData r; std::string e; Json jj;
            CHECK(parse(b, jj));
            CHECK(session_from_json(jj, r, e) && r.plugins.size() == 1 && !r.plugins[0].has_window);
        }
    }

    /*--- plugin format ------------------------------------------------------*/
    {
        SessionData d;
        d.plugins.push_back({"urn:lv2", "Lv2 Plugin", "plugins/L", true});
        SessionPlugin c;
        c.uri = "com.example.clap"; c.name = "Clap Plugin"; c.state = "plugins/C";
        c.format = "clap"; c.path = "/usr/lib/clap/example.clap";
        d.plugins.push_back(c);
        std::string text = session_to_json(d).dump();
        // an LV2 plugin is written as before: no format, no path
        Json j;
        CHECK(parse(text, j));
        CHECK(!j.find("plugins")->items()[0].find("format") && !j.find("plugins")->items()[0].find("path"));
        SessionData back; std::string err;
        CHECK(session_from_json(j, back, err));
        CHECK(back.plugins[0].format == "lv2" && back.plugins[0].path.empty());
        CHECK(back.plugins[1].format == "clap" && back.plugins[1].path == "/usr/lib/clap/example.clap");
        CHECK(back.plugins[1].uri == "com.example.clap");
        // a session from before the formats: LV2
        CHECK(parse("{\"luma_session\":1,\"plugins\":[{\"uri\":\"u\"}]}", j));
        SessionData old; CHECK(session_from_json(j, old, err) && old.plugins[0].format == "lv2");
        // CLAP without a path: the id finds the file
        CHECK(parse("{\"luma_session\":1,\"plugins\":[{\"uri\":\"id\",\"format\":\"clap\"}]}", j));
        SessionData nop; CHECK(session_from_json(j, nop, err));
        CHECK(nop.plugins[0].format == "clap" && nop.plugins[0].path.empty());
    }

    /*--- patchbay dock ------------------------------------------------------*/
    {
        SessionData d;
        d.patchbay.dock = false;
        SessionData back; std::string err; Json j;
        CHECK(parse(session_to_json(d).dump(), j));
        CHECK(session_from_json(j, back, err));
        CHECK(!back.patchbay.dock);
        // sessions from before the dock: shown
        CHECK(parse("{\"luma_session\":1,\"plugins\":[],\"patchbay\":{\"open\":true}}", j));
        SessionData old; CHECK(session_from_json(j, old, err));
        CHECK(old.patchbay.dock);
    }

    /*--- session validation -------------------------------------------------*/
    {
        SessionData s; std::string err; Json j;
        CHECK(!session_from_json(Json(), s, err));                               // not an object
        CHECK(parse(R"({"foo": 1})", j) && !session_from_json(j, s, err));       // no marker
        CHECK(parse(R"({"luma_session": 99})", j) && !session_from_json(j, s, err));   // newer
        CHECK(parse(R"({"luma_session": 1})", j) && session_from_json(j, s, err));     // empty is fine
        CHECK(s.plugins.empty() && s.links.empty());
        CHECK(parse(R"({"luma_session":1,"plugins":[{"name":"x"}]})", j) && !session_from_json(j, s, err));
        CHECK(parse(R"({"luma_session":1,"plugins":{}})", j) && !session_from_json(j, s, err));
        // state paths may not leave the session directory
        const char* evil[] = {"../x", "/etc/passwd", "a/../../b", "..", "a/..", "\\\\server\\share", "..\\x"};
        for (const char* e : evil) {
            Json p = Json::object();
            Json pl = Json::object(); pl.set("uri", "u").set("state", e);
            Json arr = Json::array(); arr.push(pl);
            p.set("luma_session", 1).set("plugins", arr);
            CHECK(!session_from_json(p, s, err));
        }
        CHECK(session_safe_relative("plugins/Amp_One") && session_safe_relative("a..b/c") && session_safe_relative("x"));
        // out of range or malformed view values fall back to defaults
        CHECK(parse(R"({"luma_session":1,"patchbay":{"zoom":50,"nodes":{"a":[1],"b":[1,"x"],"c":[1,2]}}})", j));
        CHECK(session_from_json(j, s, err));
        CHECK(s.patchbay.zoom == 1.0 && s.patchbay.nodes.size() == 1 && s.patchbay.nodes.count("c") == 1);
        // links with a missing end are dropped
        CHECK(parse(R"({"luma_session":1,"links":[{"out":"a:b"},{"out":"a:b","in":"c:d"}]})", j));
        CHECK(session_from_json(j, s, err) && s.links.size() == 1);
    }

    /*--- files a plugin refers to are copied into the session -----------------*/
    {
        namespace fs = std::filesystem;
        fs::path root = fs::temp_directory_path() / "luma_session_test";
        fs::remove_all(root);
        fs::create_directories(root / "outside" / "dir");
        fs::create_directories(root / "state" / "sub");
        { std::ofstream(root / "outside" / "sound.sf2") << "SOUNDFONT-DATA"; }
        { std::ofstream(root / "outside" / "dir" / "inner.txt") << "inner"; }
        fs::create_symlink(root / "outside" / "sound.sf2", root / "state" / "sound.sf2");
        fs::create_symlink(root / "outside" / "sound.sf2", root / "state" / "sub" / "again.sf2");
        fs::create_symlink(root / "outside" / "nothing", root / "state" / "dangling");   // to nowhere
        fs::create_directory_symlink(root / "outside" / "dir", root / "state" / "dirlink");
        { std::ofstream(root / "state" / "state.ttl") << "plain file stays"; }

        std::string err;
        CHECK(session_materialize_links(root / "state", err));
        CHECK(fs::is_regular_file(root / "state" / "sound.sf2") && !fs::is_symlink(root / "state" / "sound.sf2"));
        CHECK(fs::is_regular_file(root / "state" / "sub" / "again.sf2") && !fs::is_symlink(root / "state" / "sub" / "again.sf2"));
        { std::ifstream f(root / "state" / "sound.sf2"); std::string c; std::getline(f, c); CHECK(c == "SOUNDFONT-DATA"); }
        CHECK(fs::is_symlink(root / "state" / "dangling"));        // can't be copied, kept
        CHECK(fs::is_symlink(root / "state" / "dirlink"));         // directories are not copied
        CHECK(fs::exists(root / "outside" / "sound.sf2"));         // the original is untouched
        CHECK(!fs::exists(root / "state" / "sound.sf2.copy"));     // no leftovers
        { std::ifstream f(root / "state" / "state.ttl"); std::string c; std::getline(f, c); CHECK(c == "plain file stays"); }
        CHECK(session_materialize_links(root / "state", err));     // a second run changes nothing
        CHECK(session_materialize_links(root / "does_not_exist", err));
        fs::remove_all(root);
    }

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("all session tests passed\n");
    return 0;
}
