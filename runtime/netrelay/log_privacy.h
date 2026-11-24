#pragma once
// Logs get attached to public issues: no Steam names, no full Steam IDs in them.
#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

namespace logprivacy
{
// One pm_net log line without names and with "7656119..." Steam IDs cut to their last 4 digits (enough to tell
// members apart). Empty result = do not log the line (a friends list entry).
inline std::string Scrub(std::string s)
{
    // "-> KEY field field name with spaces": fields kept per key (docs: relay.cpp, --control protocol).
    static const struct { const char* key; int keep; } kNamed[] = {
        { "ME ", 1 }, { "PEER ", 1 }, { "WATCHER ", 1 }, { "MEMBER ", 2 }, { "LOBBY ", 3 } };
    const size_t arrow = s.find("-> ");
    if (arrow != std::string::npos)
    {
        const size_t k = arrow + 3;
        if (s.compare(k, 7, "FRIEND ") == 0)
            return {};
        for (const auto& n : kNamed)
            if (s.compare(k, std::strlen(n.key), n.key) == 0)
            {
                size_t p = k + std::strlen(n.key);
                for (int i = 0; i < n.keep && p < s.size(); i++)
                    p = (std::min)(s.find(' ', p), s.size() - 1) + 1;
                if (p < s.size())
                    s.erase(s.find_last_not_of(' ', p - 1) + 1);
                break;
            }
    }
    const char* const kRunning = "Steam running as ";
    const size_t r = s.find(kRunning);
    if (r != std::string::npos) // older logs: "Steam running as <name> (<id>)"
    {
        const size_t from = r + std::strlen(kRunning), id = s.rfind('(');
        if (id != std::string::npos && id > from)
            s.erase(from, id - from);
    }
    for (size_t i = 0; i < s.size();)
    {
        size_t e = i;
        while (e < s.size() && std::isdigit(static_cast<unsigned char>(s[e])))
            e++;
        if (e - i == 17 && s.compare(i, 7, "7656119") == 0)
        {
            s.replace(i, 13, "id-");
            e = i + 7;
        }
        i = e > i ? e : i + 1;
    }
    return s;
}
}
