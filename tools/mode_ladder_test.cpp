// Host test for src/camera/ModeLadder.hpp (the ladder from its saved text, an old mode_ladder.conf and the
// get/set_mode_ladder JSON): the aspect filter, and the manual steps (UPTO, compression, Log, order).
//   g++ -std=c++20 -O2 -Wall -Wextra -I src -I include tools/mode_ladder_test.cpp -o /tmp/mlt && /tmp/mlt
#include "camera/ModeLadder.hpp"
#include "camera/SustainedFps.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace apertar::ladder;

static int g_failed = 0;
static void check(bool ok, const char *what)
{
    std::printf("[%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok)
        ++g_failed;
}

static bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// A mode_ladder.conf as Core wrote it before the aspect filter: no aspects= line.
static const std::string kRungs = "3840x2160:16:hdr:25:none:log,3840x2160:12:sdr::lossless_jpeg,1920x1080:12:sdr";
static const std::string kModes = "3840x2160:16:hdr,3840x2160:12:sdr,1920x1080:12:sdr";   // the same list as Dynamic resolution keeps it
static const std::string kOldFile =
    "# Apertar mode ladder (T34). Core writes this file; edit it in the WebUI (Settings > Record > Mode Ladder).\n"
    "enabled=true\n"
    "ramp_ready=false\n"
    "resolutions=" + kRungs + "\n";

int main()
{
    // ---- the ladder from the text of its settings ----
    {
        const Ladder l = fromText(true, kModes, "16:9,2.39:1");
        check(l.aspects == std::vector<std::string>{ "16:9", "2.39:1" }, "fromText: the aspects, in their order");
        check(l.enabled && modesText(l.rungs) == kModes, "fromText: enabled and the modes");
        const Ladder all = fromText(true, kModes, "");
        check(all.aspects.empty() && all.enabled && modesText(all.rungs) == kModes,
              "fromText: an empty filter is All");
        const std::vector<std::string> other = { "1:1", "1.33:1", "1.85:1", "2.55:1", "4:3", "3:2", "1.37:1" };   // IMX585 decimals and the Record pane's IMX283 names
        check(fromText(true, kModes, aspectsText(other)).aspects == other, "round trip: 1:1, 1.33:1, 1.85:1, 2.55:1, 4:3, 3:2, 1.37:1");
        const Ladder none = fromText(true, "", "");
        check(none.rungs.empty() && none.enabled, "fromText: no modes text is the default list, still on");
    }

    // ---- a file without the line ----
    {
        const Ladder l = parseFile(kOldFile);
        check(l.aspects.empty(), "old file (no aspects= line): All");
        check(l.enabled && modesText(l.rungs) == kModes, "old file: enabled and the rungs as before");
        check(parseFile("").aspects.empty() && !parseFile("").enabled, "no file: All, ladder off");
    }

    // ---- a bad aspects line means All and leaves the rest alone, before or after the other lines ----
    {
        std::string many;   // 33 different ratios, one over the limit
        for (int i = 1; i <= 33; ++i)
            many += (i > 1 ? "," : "") + std::to_string(i) + ":1";
        std::string repeated;   // valid labels, but a line over the size limit
        for (int i = 0; i < 120; ++i)
            repeated += (i ? "," : "") + std::string("16:9");
        const std::vector<std::pair<std::string, std::string>> bad = {
            { "16:9,<script>", "a character outside 0-9 . :" },
            { "16:9;2.39:1", "a semicolon" },
            { "16:9,,2.39:1", "an empty label" },
            { ",16:9", "a leading comma" },
            { "16:9, 2.39:1", "a space" },
            { "2.39:1\r", "a CR (a hand edit with CRLF)" },
            { "16:9,12345678901234567", "a label over 16 characters" },
            { "All", "All, the button's name" },
            { many, "33 ratios (at most 32)" },
            { repeated, "a line over 544 characters" },
        };
        for (const auto &[value, why] : bad) {
            const Ladder first = parseFile("aspects=" + value + "\n" + kOldFile);
            const Ladder last = parseFile(kOldFile + "aspects=" + value + "\n");
            const bool ok = first.aspects.empty() && last.aspects.empty() && first.enabled && last.enabled &&
                            modesText(first.rungs) == kModes && modesText(last.rungs) == kModes;
            check(ok, ("bad aspects (" + why + "): All, rungs and enabled intact").c_str());
        }
        std::string most;   // exactly 32 is fine
        for (int i = 1; i <= 32; ++i)
            most += (i > 1 ? "," : "") + std::to_string(i) + ":1";
        check(parseFile(kOldFile + "aspects=" + most + "\n").aspects.size() == 32, "32 ratios are kept");
        check((parseFile(kOldFile + "aspects=16:9,2.39:1,16:9\n").aspects == std::vector<std::string>{ "16:9", "2.39:1" }),
              "a repeated ratio is dropped, the order kept");
        const Ladder brokenRungs = parseFile("enabled=true\nresolutions=3840x2160:99:sdr\naspects=2.39:1\n");
        check(brokenRungs.rungs.empty() && brokenRungs.enabled && brokenRungs.aspects == std::vector<std::string>{ "2.39:1" },
              "a broken resolutions line (the default list) keeps the aspects");
    }

    // ---- fromText: a text this Core cannot read leaves the rest alone ----
    {
        const Ladder broken = fromText(true, "3840x2160:99:sdr", "2.39:1");
        check(broken.rungs.empty() && broken.enabled && broken.aspects == std::vector<std::string>{ "2.39:1" },
              "fromText: a broken modes text is the default list and keeps the aspects");
        const Ladder badFilter = fromText(true, kModes, "16:9,<script>");
        check(badFilter.aspects.empty() && badFilter.enabled && modesText(badFilter.rungs) == kModes,
              "fromText: a bad filter is All, the ladder stays on");
    }

    // ---- an old mode_ladder.conf, taken over by parseFile and the text functions ----
    {
        Ladder l = parseFile(kOldFile);
        l.aspects = { "16:9" };
        const Ladder back = fromText(l.enabled, modesText(l.rungs), aspectsText(l.aspects));
        check(back.enabled && modesText(back.rungs) == kModes && back.aspects == l.aspects,
              "take-over: the old file's values come back from their text");
        check(modesText(parseFile("rungs=" + kRungs + "\n").rungs) == kModes, "parseFile: \"rungs\", the first name of resolutions");
        check(parseFile("enabled=true\nresolutions=1920x1080:12:sdr\nresolutions=3840x2160:99:sdr\n").rungs.empty(),
              "parseFile: the last resolutions line counts");
    }

    // ---- parseAspects, as set_mode_ladder aspects uses it ----
    {
        std::vector<std::string> out = { "stale" };
        std::string error;
        check(parseAspects("", out, error) && out.empty(), "parseAspects: \"\" is All");
        check(parseAspects("16:9,2.39:1", out, error) && out == std::vector<std::string>{ "16:9", "2.39:1" }, "parseAspects: two ratios");
        error.clear();
        check(!parseAspects("16:9,x", out, error) && out.empty() && contains(error, "\"x\""), "parseAspects: a bad label is refused and named");
        check(parseAspects("16:9,12-bit,10-bit", out, error) && out == std::vector<std::string>{ "16:9", "12-bit", "10-bit" },
              "parseAspects: bit depth labels next to ratios");
        check(!parseAspects("14-bit", out, error) && out.empty(), "parseAspects: an unknown bit depth is refused");
        check(aspectsText({ "16:9", "2.39:1" }) == "16:9,2.39:1" && aspectsText({}).empty(), "aspectsText: joined by commas, All empty");
    }

    // ---- parseModes with keepFields = false (an old mode_ladder.conf): the old fields are read and dropped ----
    {
        std::vector<Rung> out;
        std::string error;
        check(parseModes(kRungs, out, error, /*keepFields=*/false) && modesText(out) == kModes && out[0].compression.empty(),
              "parseModes: threshold, compression and Log of an old ladder text are dropped");
        check(parseModes("3840x2160:16:hdr:25:none:log10,1920x1080:10:sdr::lossy_3to1", out, error, false) && out.size() == 2,
              "parseModes: the old spellings of the extra fields still read");
        error.clear();
        check(!parseModes("3840x2160:99:sdr", out, error) && contains(error, "size, bits"), "parseModes: bits 99 is refused and named");
        check(!parseModes("3840x2160:16", out, error) && contains(error, "expected WIDTHxHEIGHT:BITS:hdr|sdr"), "parseModes: two fields are refused");
        check(!parseModes("", out, error) && error == "Add at least one resolution.", "parseModes: an empty text is refused");
        check(parseModes("3840x2160:16:hdr:1:2:3:4", out, error) == false, "parseModes: seven fields are refused");
    }

    // ---- toJson ----
    {
        Ladder l = parseFile(kOldFile);
        l.aspects = { "16:9", "2.39:1" };
        const std::vector<RungState> states(l.rungs.size());
        const std::string json = toJson(l, states, -1, {}, {}, {}, {});
        check(contains(json, ",\"aspects\":[\"16:9\",\"2.39:1\"],"), "toJson: \"aspects\":[\"16:9\",\"2.39:1\"]");
        check(contains(json, "\"resolutions_text\":\"" + kModes + "\""), "toJson: resolutions_text as before");
        l.aspects.clear();
        check(contains(toJson(l, states, -1, {}, {}, {}, {}), ",\"aspects\":[],"), "toJson: All is \"aspects\":[]");
    }

    // ---- toJson: the steps, with the cap each serves from and the step that is never used ----
    {
        Ladder l = fromText(true, kModes, "");
        std::vector<RungState> states(3);
        states[0].usable = states[1].usable = states[2].usable = true;
        states[0].modeCeiling = 20;
        states[1].modeCeiling = 20;
        states[2].modeCeiling = 33;
        std::vector<StepInfo> info(3);
        info[0].fps30 = 20; info[0].fpsShort = 27; info[0].minutes = 5; info[0].basis = "unconfirmed"; info[0].wall = "back end"; info[0].why = "first";
        info[1].neverUsed = true; info[1].why = "second \"quoted\"";
        const std::string json = toJson(l, states, 0, info, {}, {}, {});
        check(contains(json, "\"steps\":[{\"label\":\"4K Clear HDR 16-bit\",\"cap\":20,\"from\":0,\"fps30\":20,\"fps_short\":27,\"minutes\":5,"
                             "\"basis\":\"unconfirmed\",\"wall\":\"back end\",\"never_used\":false,\"why\":\"first\","),
              "toJson steps: label, cap, from, the table's numbers, the take length and the sentence");
        check(contains(json, "\"label\":\"4K SDR 12-bit\",\"cap\":20,\"from\":20,") && contains(json, "\"never_used\":true,\"why\":\"second \\\"quoted\\\"\""),
              "toJson steps: the second step serves nothing above the first (from 20), never_used, the text is escaped");
        check(contains(json, "\"label\":\"1920x1080 SDR 12-bit\",\"cap\":33,\"from\":20,"), "toJson steps: the third serves 20 to 33");
        check(!contains(json, "ramp_ready") && !contains(json, "\"threshold\""), "toJson: no ramp_ready, no threshold");
    }

    // ---- Dynamic resolution: the order and the choice (table C), default list, no crops, TDN off, Log off ----
    {
        using namespace apertar::sustained;
        struct M { Rung mode; double ceiling; };
        const auto rung = [](unsigned w, unsigned h, unsigned bits, bool hdr) { Rung r; r.width = w; r.height = h; r.bits = bits; r.clearHdr = hdr; return r; };
        const M list[] = { { rung(3840, 2160, 16, true), 30 }, { rung(1920, 1080, 16, true), 30 }, { rung(3840, 2160, 12, true), 30 },
                           { rung(3840, 2160, 12, false), 60 }, { rung(1920, 1080, 12, false), 60 }, { rung(3840, 2160, 10, false), 60 },
                           { rung(1920, 1080, 10, false), 60 } };
        for (const Kind kind : { Kind::Nvme, Kind::UsbSsd }) {
            Context context;
            context.storage = kind;
            std::vector<Candidate> candidates;
            for (const M &m : list) {
                Candidate c;
                c.mode = m.mode;
                const Mode mode{ m.mode.width, m.mode.height, m.mode.clearHdr, m.mode.bits, m.mode.width <= 1920 };
                c.usable = true;
                c.cap = capFor(context, mode, m.ceiling).fps;
                candidates.push_back(c);
            }
            const auto pick = [&](double fps) { const int i = chooseMode(candidates, fps); return i < 0 ? std::string("none") : label(candidates[static_cast<size_t>(i)].mode); };
            if (kind == Kind::Nvme) {
                check(pick(23) == "4K Clear HDR 16-bit" && pick(24) == "1920x1080 Clear HDR 16-bit" && pick(30) == "1920x1080 Clear HDR 16-bit",
                      "table C NVMe: up to 23 fps 4K Clear HDR 16-bit, 24 to 30 the HD one");
                check(pick(33) == "4K SDR 12-bit" && pick(34) == "1920x1080 SDR 12-bit" && pick(60) == "1920x1080 SDR 12-bit",
                      "table C NVMe: 33 fps 4K SDR 12-bit, 34 to 60 HD SDR 12-bit");
                check(pick(80) == "1920x1080 SDR 12-bit", "table C NVMe: above 60 nothing holds it, the highest cap is used");
            } else {
                check(pick(9) == "4K Clear HDR 16-bit" && pick(25) == "1920x1080 Clear HDR 16-bit" && pick(26) == "1920x1080 SDR 12-bit" &&
                          pick(33) == "1920x1080 SDR 12-bit" && pick(60) == "1920x1080 SDR 12-bit",
                      "table C USB SSD: 9 fps 4K Clear HDR 16-bit, 25 the HD one, 26 to 33 HD SDR 12-bit, above that clamped");
            }
        }
        std::vector<Candidate> order(3);
        order[0].mode = rung(3840, 1744, 12, false); order[0].crop = true;
        order[1].mode = rung(1920, 1080, 12, false);
        order[2].mode = rung(3840, 2160, 12, false);
        const std::vector<size_t> by = tryOrder(order);
        check(by[0] == 2 && by[1] == 1 && by[2] == 0, "tryOrder: a crop-in after the full-frame modes of its class");
        order[1].usable = order[2].usable = false;
        order[0].usable = true;
        order[0].cap = 33;
        check(chooseMode(order, 50) == 0 && chooseMode(order, 25) == 0, "chooseMode: a lone usable mode is the answer, clamped or not");
        order[0].usable = false;
        check(chooseMode(order, 25) == -1, "chooseMode: no usable mode is -1");
        const Ladder owner = parseFile("enabled=true\nresolutions=3840x2160:16:hdr:25:lossless_jpeg,3840x2160:12:sdr:30:lossless_jpeg\naspects=\n");
        check(owner.enabled && modesText(owner.rungs) == "3840x2160:16:hdr,3840x2160:12:sdr" && owner.rungs[0].compression.empty(),
              "take-over: the owner's ladder becomes the enabled list, thresholds and compression dropped");
    }

    // ---- a list saved on another sensor: skipped, kept, never an error unless newly sent ----
    {
        const auto mk = [](unsigned w, unsigned h, unsigned bits, bool hdr) { Rung r; r.width = w; r.height = h; r.bits = bits; r.clearHdr = hdr; return r; };
        // The IMX585 list on an IMX477: only the HD 12-bit SDR rung is a mode of this sensor.
        const Ladder saved = fromText(true, "3840x2160:16:hdr,3840x2160:12:hdr,3840x2160:12:sdr,1920x1080:12:sdr,1920x1080:10:sdr", "");
        const auto states = [](const Ladder &l, const std::vector<Rung> &own) {
            std::vector<RungState> s;
            for (const Rung &r : l.rungs) {
                RungState st;
                st.valid = std::any_of(own.begin(), own.end(), [&](const Rung &o) { return sameMode(o, r); });
                st.usable = st.valid;
                st.modeCeiling = st.valid ? 30 : 0;
                s.push_back(st);
            }
            return s;
        };
        const std::vector<Rung> own = { mk(1920, 1080, 12, false), mk(4056, 3040, 12, false) };
        std::vector<std::string> errors, warnings;
        validateModes(saved, states(saved, own), errors, warnings, saved.rungs);
        check(errors.empty() && warnings.size() == 1 && contains(warnings[0], "4 saved modes belong to another sensor"),
              "foreign rungs: saved ones are skipped with one warning, no error");
        errors.clear(); warnings.clear();
        validateModes(saved, states(saved, own), errors, warnings);
        check(errors.size() == 4 && contains(errors[0], "is not a mode of this sensor."),
              "foreign rungs: sent as new text, each is still an error");
        const std::vector<Rung> native = nativeRungs(saved, states(saved, own));
        check(native.size() == 1 && modesText(native) == "1920x1080:12:sdr", "foreign rungs: nativeRungs keeps only this sensor's");
        // enable 4056x3040 on the IMX477, then disable it again: the foreign rungs stay in the saved text.
        std::vector<Rung> list = saved.rungs;
        applyEdit(list, { mk(4056, 3040, 12, false) }, true);
        check(modesText(list) == modesText(saved.rungs) + ",4056x3040:12:sdr", "foreign rungs: enable appends, the saved ones stay");
        applyEdit(list, { mk(1920, 1080, 12, false) }, false);
        check(modesText(list) == "3840x2160:16:hdr,3840x2160:12:hdr,3840x2160:12:sdr,1920x1080:10:sdr,4056x3040:12:sdr",
              "foreign rungs: disable removes only that rung");
        // A newly enabled foreign mode is an error; one already saved is carried silently.
        Ladder edited = saved;
        edited.rungs = { mk(3840, 2160, 16, true), mk(2000, 1000, 12, false) };
        errors.clear(); warnings.clear();
        validateModes(edited, states(edited, own), errors, warnings, saved.rungs);
        check(errors.size() == 1 && contains(errors[0], "2000x1000 SDR 12-bit is not a mode"), "foreign rungs: a newly sent foreign mode is an error, a saved one is not");
        Ladder twice = saved;
        twice.rungs.push_back(mk(3840, 2160, 16, true));
        errors.clear(); warnings.clear();
        validateModes(twice, states(twice, own), errors, warnings, saved.rungs);
        check(errors.size() == 1 && contains(errors[0], "is listed twice."), "foreign rungs: listed twice stays an error");
        // All saved rungs foreign: no native rung, the chooser's list is the default (empty native list).
        Ladder allForeign = fromText(true, "3840x2160:16:hdr,3840x2160:12:hdr", "");
        check(nativeRungs(allForeign, states(allForeign, own)).empty(), "foreign rungs: all foreign leaves no native rung (default list)");
        // Record time: a rung whose state is not usable is never chosen, wherever it ranks.
        std::vector<Candidate> c(2);
        c[0].mode = mk(3840, 2160, 16, true);  c[0].usable = false; c[0].cap = 25;
        c[1].mode = mk(1920, 1080, 12, false); c[1].usable = true;  c[1].cap = 30;
        check(chooseMode(c, 10) == 1 && chooseMode(c, 60) == 1, "chooseMode: a foreign (unusable) rung is never picked, even when it ranks first");
    }

    // ---- the TDN option: off for an unbinned mode, back on for a binned one it turned off for ----
    {
        const auto same = [](TdnChoice c, bool tdn, bool restore) { return c.tdn == tdn && c.restore == restore; };
        check(same(tdnForMode(true, true, true, false), false, true), "tdn option: 4K with TDN on turns it off and remembers");
        check(same(tdnForMode(true, true, false, false), false, false), "tdn option: 4K with TDN already off changes nothing, nothing to restore");
        check(same(tdnForMode(true, true, false, true), false, true), "tdn option: 4K again keeps the memory");
        check(same(tdnForMode(true, false, false, true), true, false), "tdn option: HD after our turn-off turns TDN back on");
        check(same(tdnForMode(true, false, false, false), false, false), "tdn option: HD with TDN off by the operator stays off");
        check(same(tdnForMode(true, false, true, false), true, false), "tdn option: HD with TDN on changes nothing");
        check(same(tdnForMode(false, true, true, false), true, false) && same(tdnForMode(false, false, false, true), false, true),
              "keep: TDN is never touched");
        Ladder l = fromText(true, kModes, "", true);
        check(l.tdnOff && contains(toJson(l, std::vector<RungState>(3), -1, {}, {}, {}, {}), "\"enabled\":true,\"tdn\":\"off_in_4k\","),
              "toJson: tdn off_in_4k");
        check(!fromText(true, kModes, "").tdnOff && contains(toJson(fromText(true, kModes, ""), std::vector<RungState>(3), -1, {}, {}, {}, {}), "\"tdn\":\"keep\""),
              "toJson: tdn keep by default");
    }

    // ---- manual steps: UPTO, compression and Log per mode, and the order ----
    {
        const std::string longText = "3840x2160:16:hdr:25::on,3840x2160:12:sdr:33:lossless_jpeg:on,1920x1080:12:sdr:50,1920x1080:10:sdr";
        std::vector<Rung> r;
        std::string error;
        check(parseModes(longText, r, error) && r.size() == 4, "long form: parses");
        check(r[0].upTo == 25 && r[0].formatSet.empty() && r[0].log == 1, "long form: UPTO 25, compression auto, Log on");
        check(r[1].upTo == 33 && r[1].formatSet == "lossless_jpeg" && r[1].log == 1, "long form: all three set");
        check(r[2].upTo == 50 && r[2].formatSet.empty() && r[2].log == -1, "long form: only UPTO");
        check(fieldsAuto(r[3]), "short form: a mode with three fields is all auto");
        check(modesText(r) == "3840x2160:16:hdr:25::on,3840x2160:12:sdr:33:lossless_jpeg:on,1920x1080:12:sdr:50,1920x1080:10:sdr",
              "long form: prints the long form for a set mode, short for an auto one");
        std::vector<Rung> again;
        check(parseModes(modesText(r), again, error) && modesText(again) == modesText(r), "long form: print then parse round trip");
        check(parseModes("3840x2160:12:sdr:auto:auto:auto,1920x1080:12:sdr:::", again, error) && modesText(again) == "3840x2160:12:sdr,1920x1080:12:sdr",
              "auto words and empty fields are auto: the short form is printed");
        check(modesText(fromText(true, kModes, "").rungs) == kModes, "short form while every field is auto");
        check(parseModes("3840x2160:12:sdr:25:none:8", r, error) && r[0].log == 1 && r[0].formatSet == "none", "legacy Log word 8 is on");
        check(parseModes("3840x2160:12:sdr:25:none:12", r, error) && r[0].log == 1, "legacy Log word 12 is on");
        check(parseModes("3840x2160:12:sdr:25:none:0", r, error) && r[0].log == 0, "legacy Log word 0 is off");
        for (const char *bad : { "3840x2160:12:sdr:0", "3840x2160:12:sdr:281", "3840x2160:12:sdr:x", "3840x2160:12:sdr:25:zip",
                                 "3840x2160:12:sdr:25:none:maybe", "3840x2160:12:sdr:25:none:on:more", "3840x2160:12:sdr:-5" })
            check(!parseModes(bad, r, error), (std::string("rejected: ") + bad).c_str());
        check(parseModes("3840x2160:12:sdr:1:none:on,3840x2160:16:hdr:280", r, error), "UPTO 1 and 280 are in range");
        // An old mode_ladder.conf keeps its fields out of the ladder, even ones the long form would refuse.
        const Ladder old = parseFile("enabled=true\nresolutions=3840x2160:12:sdr:500:zip:log,1920x1080:12:sdr:50:none:12\n");
        check(old.enabled && modesText(old.rungs) == "3840x2160:12:sdr,1920x1080:12:sdr", "parseFile still drops fields 4-6");
        check(fromText(true, "3840x2160:12:sdr:25::on", "").rungs[0].upTo == 25 && !fromText(true, "3840x2160:12:sdr:25::on", "").manualOrder,
              "fromText keeps the fields; the order is auto by default");
        check(fromText(true, kModes, "", false, true).manualOrder, "fromText: dynres_order=manual");

        // The cap of a step.
        Rung step;
        check(stepCap(step, true, 40, 33) == 33, "stepCap: auto is the table cap");
        step.upTo = 25;
        check(stepCap(step, true, 40, 33) == 25, "stepCap: UPTO below the table");
        step.upTo = 35;
        check(stepCap(step, true, 40, 33) == 35, "stepCap: UPTO above the table is the operator's call");
        check(stepCap(step, true, 40, 0) == 35, "stepCap: UPTO is usable when the table says 0");
        step.upTo = 60;
        check(stepCap(step, true, 40, 33) == 40, "stepCap: UPTO never exceeds the mode's ceiling");
        check(stepCap(step, false, 40, 33) == 0, "stepCap: a mode the format cannot run stays 0");
        step.formatSet = "none";
        check(effectiveCompression(step) == "none", "effectiveCompression: the set one wins over the table's");
        step.formatSet.clear();
        step.compression = "lossless_jpeg";
        check(effectiveCompression(step) == "lossless_jpeg", "effectiveCompression: auto is the table's");

        // The chooser: a manual UPTO above a 0 table cap, and the saved order.
        const auto cand = [](unsigned w, unsigned h, unsigned bits, bool hdr, double upTo, double table) {
            Candidate c;
            c.mode.width = w; c.mode.height = h; c.mode.bits = bits; c.mode.clearHdr = hdr; c.mode.upTo = upTo;
            c.usable = true;
            c.cap = stepCap(c.mode, true, 60, table);
            return c;
        };
        std::vector<Candidate> c = { cand(3840, 2160, 16, true, 25, 0), cand(1920, 1080, 12, false, 0, 60) };
        check(c[0].cap == 25 && chooseMode(c, 25) == 0 && chooseMode(c, 30) == 1, "chooseMode: UPTO 25 on a step the table gives 0 serves 25");
        c = { cand(1920, 1080, 12, false, 0, 60), cand(3840, 2160, 16, true, 25, 40) };
        check(chooseMode(c, 24) == 1, "chooseMode: auto order tries Clear HDR first");
        check(chooseMode(c, 24, true) == 0, "chooseMode: manual order tries the saved order, the HD step first");
        check(useOrder(c, true) == std::vector<size_t>({ 0, 1 }) && useOrder(c, false) == std::vector<size_t>({ 1, 0 }),
              "useOrder: manual = saved, auto = tryOrder");

        // E5: the threshold only chooses the mode. Above every threshold the highest one runs (the fps is then kept by
        // CameraController, bounded by the sensor ceiling); a step with threshold 0 and no UPTO is still skipped.
        c = { cand(3840, 2160, 16, true, 0, 25), cand(3840, 2160, 12, false, 0, 33) };
        c[0].ceiling = 30;
        c[1].ceiling = 60;
        check(chooseMode(c, 50) == 1 && chooseMode(c, 280) == 1 && c[1].cap == 33 && c[1].ceiling == 60,
              "chooseMode: 50 fps on a ladder topping out at 33 runs the top step; its cap stays 33, its sensor ceiling 60");
        c = { cand(3840, 2160, 16, true, 0, 0), cand(1920, 1080, 12, false, 0, 33) };
        check(chooseMode(c, 24) == 1 && chooseMode(c, 50) == 1, "chooseMode: a step with threshold 0 and no UPTO is skipped at every fps");

        // The reply: order, the long text, the step fields.
        Ladder l = fromText(true, "3840x2160:16:hdr:25::on,1920x1080:12:sdr", "", false, true);
        std::vector<RungState> st(2);
        for (RungState &x : st) { x.valid = x.usable = true; x.modeCeiling = 30; x.ceilingBy[0] = 30; }
        std::vector<StepInfo> info(2);
        info[0].upToSuggested = 20; info[0].compressionSuggested = "none"; info[0].format = "none"; info[0].logEffective = true; info[0].logAvailable = true;
        const std::string json = toJson(l, st, 0, info, {}, {}, {});
        check(contains(json, "\"order\":\"manual\"") && contains(json, "\"resolutions_text\":\"3840x2160:16:hdr:25::on,1920x1080:12:sdr\""),
              "toJson: order and the long resolutions_text");
        check(contains(json, "\"mode\":\"3840x2160:16:hdr\"") && contains(json, "\"up_to_set\":25,\"up_to_suggested\":20,\"over_measured\":true"),
              "toJson: mode key, up_to_set, up_to_suggested, over_measured");
        check(contains(json, "\"log_set\":\"on\",\"log\":true,\"log_available\":true") && contains(json, "\"log_set\":\"auto\""),
              "toJson: log_set, log, log_available");
        check(contains(json, "\"compression_set\":\"\",\"compression_suggested\":\"none\",\"compression\":\"none\""),
              "toJson: compression_set, compression_suggested, compression");
        check(contains(toJson(fromText(true, kModes, ""), std::vector<RungState>(3), -1, {}, {}, {}, {}), "\"order\":\"auto\""), "toJson: order auto");
        {
            // E6: a step running above its table cap is over_measured without an UPTO.
            Ladder l1 = fromText(true, "3840x2160:12:sdr", "");
            RungState st1;
            st1.usable = true;
            st1.modeCeiling = 60;
            StepInfo i1;
            i1.upToSuggested = 33;
            i1.overMeasured = true;
            check(contains(toJson(l1, { st1 }, 0, { i1 }, {}, {}, {}), "\"up_to_set\":0,\"up_to_suggested\":33,\"over_measured\":true"),
                  "toJson: over_measured when the step runs above its suggested cap");
            i1.overMeasured = false;
            check(contains(toJson(l1, { st1 }, 0, { i1 }, {}, {}, {}), "\"over_measured\":false"), "toJson: not over_measured at or under the cap");

            // E7, E8: the levers and each step's lever_caps, after the existing keys.
            i1.leverCaps = { { "phase_lock", 25 }, { "aids", 24 } };
            Lever lock;
            lock.name = "phase_lock";
            lock.label = "Frame-rate phase lock";
            lock.on = true;
            lock.setOn = "{\"cmd\":\"set_fps_phase_lock\",\"enabled\":\"true\"}";
            lock.setOff = "{\"cmd\":\"set_fps_phase_lock\",\"enabled\":\"false\"}";
            lock.effect = "costs 1 fps";
            lock.basis = "derived";
            Lever aids;
            aids.name = "aids";
            aids.optimal = true;
            aids.setOff = "[{\"cmd\":\"set_focus_peaking_enabled\",\"enabled\":\"false\"},{\"cmd\":\"set_zebra_enabled\",\"enabled\":\"false\"}]";
            const std::string json = toJson(l1, { st1 }, 0, { i1 }, {}, {}, {}, { lock, aids }, 25);
            check(contains(json, "\"log_available\":false,\"lever_caps\":{\"phase_lock\":25,\"aids\":24}}"),
                  "toJson: lever_caps after log_available, only the levers that change the step");
            check(contains(json, "\"warnings\":[],\"target_minutes\":25,\"levers\":[{\"name\":\"phase_lock\",\"label\":\"Frame-rate phase lock\","
                                 "\"on\":true,\"optimal\":false,\"set_on\":{\"cmd\":\"set_fps_phase_lock\",\"enabled\":\"true\"},"
                                 "\"set_off\":{\"cmd\":\"set_fps_phase_lock\",\"enabled\":\"false\"},\"effect\":\"costs 1 fps\",\"basis\":\"derived\"}"),
                  "toJson: target_minutes and levers with set_on and set_off as sent");
            check(contains(json, "\"set_off\":[{\"cmd\":\"set_focus_peaking_enabled\"") && json.back() == '}',
                  "toJson: a lever that needs two commands carries an array");
            check(contains(toJson(l1, { st1 }, 0, { StepInfo() }, {}, {}, {}), "\"lever_caps\":{}}") &&
                      contains(toJson(l1, { st1 }, 0, { StepInfo() }, {}, {}, {}), ",\"target_minutes\":25,\"levers\":[]}"),
                  "toJson: no levers, an empty lever_caps and levers");
        }
        // enable_mode adds a mode with auto fields.
        std::vector<Rung> list;
        parseModes("3840x2160:12:sdr", list, error);
        std::vector<Rung> edit;
        parseModes("1920x1080:12:sdr:50:none:on", edit, error);
        applyEdit(list, edit, true);
        check(modesText(list) == "3840x2160:12:sdr,1920x1080:12:sdr", "applyEdit: an enabled mode starts with auto fields");
        parseModes("3840x2160:12:sdr:30::off,1920x1080:12:sdr:50", list, error);
        parseModes("3840x2160:12:sdr", edit, error);
        applyEdit(list, edit, false);
        check(modesText(list) == "1920x1080:12:sdr:50", "applyEdit: a disabled mode leaves with its fields");
    }

    // ---- a format per step (round 3) ----
    {
        std::string error;
        std::vector<Rung> r;
        // every format word parses and prints back
        for (const char *word : kFormatWords) {
            const std::string text = std::string("3840x2160:10:sdr:30:") + word;
            check(parseModes(text, r, error) && r[0].formatSet == word && modesText(r) == text,
                  (std::string("format word parses and prints: ") + word).c_str());
        }
        check(!parseModes("3840x2160:10:sdr:30:prores_422", r, error) && contains(error, "format"), "an unknown format word is refused");
        // the old compression words read the same, and an old text is unchanged
        check(parseModes("3840x2160:16:hdr:25:none:on,3840x2160:12:sdr::lossy_5to1,1920x1080:12:sdr", r, error) &&
                  r[0].formatSet == "none" && r[1].formatSet == "lossy_5to1" && r[2].formatSet.empty() &&
                  modesText(r) == "3840x2160:16:hdr:25:none:on,3840x2160:12:sdr::lossy_5to1,1920x1080:12:sdr",
              "old compression words keep their place and meaning");
        check(effectiveCompression(r[1]) == "lossy_5to1" && effectiveCompression(r[2]) == "lossless_jpeg", "effectiveCompression: the step's word, else the default");
        Rung proRes;
        proRes.formatSet = "prores_hq";
        check(effectiveCompression(proRes) == "lossless_jpeg", "effectiveCompression: a ProRes step has no raw compression of its own");
        check(parseModes("1920x1080:10:sdr:::off", r, error) && modesText(r) == "1920x1080:10:sdr:::off", "log only, format auto");
        check(parseModes("1920x1080:10:sdr::h264:off", r, error) && r[0].formatSet == "h264" && r[0].log == 0, "h264 with Log off");
        // the same mode twice: allowed with another format, refused with the same (auto is one value)
        std::vector<RungState> st(2);
        for (RungState &x : st) x.valid = x.usable = true;
        Ladder l;
        std::vector<std::string> errors, warnings;
        check(parseModes("3840x2160:10:sdr:30:lossless_jpeg,3840x2160:10:sdr:50:prores", l.rungs, error), "same mode, two formats parses");
        validateModes(l, st, errors, warnings);
        check(errors.empty(), "same mode with two formats is accepted");
        errors.clear();
        parseModes("3840x2160:10:sdr:30:prores,3840x2160:10:sdr:50:prores", l.rungs, error);
        validateModes(l, st, errors, warnings);
        check(errors.size() == 1 && contains(errors[0], "listed twice"), "same mode, same format is listed twice");
        errors.clear();
        parseModes("3840x2160:10:sdr:30,3840x2160:10:sdr:50", l.rungs, error);
        validateModes(l, st, errors, warnings);
        check(errors.size() == 1 && contains(errors[0], "listed twice"), "same mode, both auto is listed twice");
        errors.clear();
        parseModes("3840x2160:10:sdr:30,3840x2160:10:sdr:50:prores", l.rungs, error);
        validateModes(l, st, errors, warnings);
        check(errors.empty(), "same mode, auto and a format is accepted");
        // a saved foreign step is carried by mode and format
        st[1].valid = false;
        errors.clear();
        validateModes(l, st, errors, warnings, { l.rungs[1] });
        check(errors.empty(), "a carried step of another sensor is kept");
        errors.clear();
        Rung other = l.rungs[1];
        other.formatSet = "h264";
        validateModes(l, st, errors, warnings, { other });
        check(errors.size() == 1, "a carried step is matched on mode and format");
        // applyEdit with repeats
        std::vector<Rung> list, edit;
        parseModes("3840x2160:10:sdr:30:lossless_jpeg,3840x2160:10:sdr:50:prores,1920x1080:10:sdr", list, error);
        parseModes("3840x2160:10:sdr", edit, error);
        applyEdit(list, edit, true);
        check(list.size() == 3, "enable_mode adds nothing when the mode has a step in some format");
        applyEdit(list, edit, false);
        check(modesText(list) == "1920x1080:10:sdr", "disable_mode removes every step of the mode");
        parseModes("1920x1080:12:sdr", edit, error);
        applyEdit(list, edit, true);
        check(modesText(list) == "1920x1080:10:sdr,1920x1080:12:sdr", "enable_mode adds an auto step for a new mode");
        Rung a, b;
        a.formatSet = "prores";
        check(!sameStep(a, b) && sameMode(a, b) && sameStep(a, a), "sameStep: mode and format");
        // JSON
        {
            Ladder one;
            parseModes("3840x2160:10:sdr:30:prores_hq", one.rungs, error);
            RungState state;
            state.valid = state.usable = true;
            state.modeCeiling = 30;
            state.ceilingBy[5] = 30;
            StepInfo info;
            info.format = "prores_hq";
            const std::string json = toJson(one, { state }, 0, { info }, {}, {}, {}, {}, 25, "prores", "ProRes 422 HQ");
            check(contains(json, "\"record_format\":\"prores\",\"record_format_label\":\"ProRes 422 HQ\""), "toJson: record_format and label at the top");
            check(contains(json, "\"key\":\"3840x2160:10:sdr:prores_hq\",\"format_set\":\"prores_hq\",\"format\":\"prores_hq\",\"format_label\":\"ProRes 422 HQ\""),
                  "toJson: key, format_set, format, format_label");
            check(contains(json, "\"ceilings\":{\"none\":0,\"lossless_jpeg\":0,\"lossy_3to1\":0,\"lossy_5to1\":0,\"mlv\":0,\"prores_hq\":30,"
                                 "\"prores\":0,\"prores_lt\":0,\"prores_proxy\":0,\"h264\":0}"),
                  "toJson: ceilings per format word");
            check(contains(json, "\"compression_set\":\"\",") && contains(json, "\"compression\":\"\","),
                  "toJson: compression fields are empty for a ProRes step");
            Ladder raw;
            parseModes("3840x2160:10:sdr:30:lossy_3to1,3840x2160:10:sdr", raw.rungs, error);
            StepInfo i0, i1;
            i0.format = "lossy_3to1";
            i1.format = "lossless_jpeg";
            const std::string rawJson = toJson(raw, { state, state }, 0, { i0, i1 }, {}, {}, {});
            check(contains(rawJson, "\"key\":\"3840x2160:10:sdr:lossy_3to1\"") && contains(rawJson, "\"key\":\"3840x2160:10:sdr\"") &&
                      contains(rawJson, "\"compression_set\":\"lossy_3to1\"") && contains(rawJson, "\"compression\":\"lossless_jpeg\""),
                  "toJson: raw steps keep compression_set/compression as copies; an auto step's key is its mode");
        }
        // the chooser takes the step, not the mode
        {
            std::vector<Candidate> c(2);
            parseModes("3840x2160:10:sdr:30:lossless_jpeg,3840x2160:10:sdr:50:prores", l.rungs, error);
            c[0].mode = l.rungs[0]; c[0].usable = true; c[0].cap = 30; c[0].format = "lossless_jpeg";
            c[1].mode = l.rungs[1]; c[1].usable = true; c[1].cap = 50; c[1].format = "prores";
            check(chooseMode(c, 25, true) == 0 && chooseMode(c, 40, true) == 1 && chooseMode(c, 60, true) == 1,
                  "chooseMode: the same mode in two formats is two steps");
        }
    }

    std::printf("%s (%d failed)\n", g_failed ? "FAILED" : "PASSED", g_failed);
    return g_failed ? 1 : 0;
}
