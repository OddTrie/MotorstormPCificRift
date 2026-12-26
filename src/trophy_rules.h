/* Trophy progress, shared by the game (settings_menu.cpp, trophy_progress.cpp) and the
 * launcher (launcher/trophies.inc).
 *
 * The rules are the game's own data/trophiesandrewards/Trophies.trophy, from the player's
 * ms2.psarc (the game keeps a copy as <gamedata>/trophies/NPWR00214.rules.xml). Each
 * <Trophy>, in trophy id order, has <Rule>s: { StatName, Comparator, Value }, e.g.
 * global.totalracetime >= 3600. The stats are in the save (AUTOSAVE.DAT, XML):
 *   <Chunk name = "global"> <Key name="totalracetime" value = "3396.73" /> ...
 * so global.totalracetime is chunk "global", key "totalracetime". A counter the game has
 * not written yet is 0. Header only, std only. */
#pragma once
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace trophy_rules {

struct Rule { std::string stat, op; double value = 0; };
typedef std::vector<std::vector<Rule>> Rules;            /* [trophy id] */
typedef std::map<std::string, double> Stats;             /* "chunk.key", lower case */

inline std::string lower(std::string s) { for (char& c : s) c = (char)std::tolower((unsigned char)c); return s; }

inline std::string tag(const std::string& s, size_t from, size_t to, const char* t)
{
    const std::string a = std::string("<") + t + ">", b = std::string("</") + t + ">";
    const size_t p = s.find(a, from);
    if (p == std::string::npos || p >= to) return "";
    const size_t q = s.find(b, p);
    if (q == std::string::npos || q > to) return "";
    std::string v = s.substr(p + a.size(), q - p - a.size());
    while (!v.empty() && std::isspace((unsigned char)v.back())) v.pop_back();
    size_t k = 0; while (k < v.size() && std::isspace((unsigned char)v[k])) k++;
    v = v.substr(k);
    /* the comparator is written raw (">=") or escaped */
    for (size_t e; (e = v.find("&gt;")) != std::string::npos;) v.replace(e, 4, ">");
    for (size_t e; (e = v.find("&lt;")) != std::string::npos;) v.replace(e, 4, "<");
    return v;
}

inline Rules parse_rules(const std::string& x)
{
    Rules r;
    for (size_t p = x.find("<Trophy>"); p != std::string::npos; p = x.find("<Trophy>", p + 1)) {
        const size_t e = x.find("</Trophy>", p);
        if (e == std::string::npos) break;
        std::vector<Rule> v;
        for (size_t q = x.find("<Rule>", p); q != std::string::npos && q < e; q = x.find("<Rule>", q + 1)) {
            const size_t qe = x.find("</Rule>", q);
            if (qe == std::string::npos || qe > e) break;
            Rule ru;
            ru.stat = lower(tag(x, q, qe, "StatName"));
            ru.op = tag(x, q, qe, "Comparator");
            ru.value = atof(tag(x, q, qe, "Value").c_str());
            if (!ru.stat.empty()) v.push_back(ru);
        }
        r.push_back(v);
    }
    return r;
}

inline Stats parse_save(const std::string& s)
{
    Stats st;
    for (size_t c = s.find("<Chunk name"); c != std::string::npos; c = s.find("<Chunk name", c + 1)) {
        const size_t q1 = s.find('"', c), q2 = q1 == std::string::npos ? q1 : s.find('"', q1 + 1);
        const size_t ce = s.find("</Chunk>", c);
        if (q2 == std::string::npos || ce == std::string::npos) break;
        const std::string chunk = lower(s.substr(q1 + 1, q2 - q1 - 1));
        for (size_t k = s.find("<Key name=\"", q2); k != std::string::npos && k < ce; k = s.find("<Key name=\"", k + 1)) {
            const size_t n0 = k + 11, n1 = s.find('"', n0);
            const size_t v = s.find("value", n1), v0 = v == std::string::npos ? v : s.find('"', v), v1 = v0 == std::string::npos ? v0 : s.find('"', v0 + 1);
            if (n1 == std::string::npos || v1 == std::string::npos || v1 > ce) break;
            const std::string val = lower(s.substr(v0 + 1, v1 - v0 - 1));
            double d;
            if (val == "true") d = 1; else if (val == "false") d = 0;
            else { char* end = nullptr; d = strtod(val.c_str(), &end); if (end == val.c_str()) continue; }
            st[chunk + "." + lower(s.substr(n0, n1 - n0))] = d;
        }
    }
    return st;
}

/* Progress toward trophy `id`: false when there is nothing to count (a one-off feat, a
 * "less than" record, a ranking, a count the game works out itself). `earned_others`:
 * trophies earned other than this one, for the platinum. */
inline bool progress(const Rules& rules, const Stats& st, int id, int earned_others, int total,
                     double& frac, std::string& text)
{
    if (id < 0 || id >= (int)rules.size()) return false;
    const std::vector<Rule>& v = rules[id];
    char b[96];
    if (v.empty()) {                                  /* the platinum: every other trophy */
        if (total < 2) return false;
        frac = std::min(1.0, earned_others / double(total - 1));
        snprintf(b, sizeof b, "%d / %d", earned_others, total - 1);
        text = b; return true;
    }
    auto get = [&](const std::string& k) { auto it = st.find(k); return it == st.end() ? 0.0 : it->second; };
    for (const Rule& r : v) {
        if (r.op != ">=" || r.value <= 1) return false;
        if (r.stat.find(".ranking") != std::string::npos) return false;
        if (r.stat.size() > 9 && r.stat.compare(r.stat.size() - 9, 9, ".unlocked") == 0) return false;
    }
    if (v.size() > 1) {                               /* several counts: how many are done */
        int done = 0; double sum = 0, want = 0;
        for (const Rule& r : v) { const double c = get(r.stat); done += c >= r.value; sum += std::min(c, r.value); want += r.value; }
        frac = want > 0 ? sum / want : 0;
        snprintf(b, sizeof b, "%d / %d", done, (int)v.size());
        text = b; return true;
    }
    const Rule& r = v[0];
    const double c = std::max(0.0, get(r.stat));
    frac = std::min(1.0, c / r.value);
    if (r.stat.find("racetime") != std::string::npos) {
        if (r.value <= 7200) snprintf(b, sizeof b, "%d / %d min", (int)(std::min(c, r.value) / 60), (int)(r.value / 60));
        else snprintf(b, sizeof b, "%.1f / %g h", std::floor(std::min(c, r.value) / 360) / 10, r.value / 3600);
    } else if (r.stat.find("distance") != std::string::npos)
        snprintf(b, sizeof b, "%.1f / %g km", std::floor(std::min(c, r.value) / 100) / 10, r.value / 1000);
    else if (r.stat.find("jump") != std::string::npos)
        snprintf(b, sizeof b, "%d / %d m", (int)c, (int)r.value);
    else
        snprintf(b, sizeof b, "%d / %d", (int)std::min(std::floor(c), r.value), (int)r.value);
    text = b;
    return true;
}

} // namespace trophy_rules
