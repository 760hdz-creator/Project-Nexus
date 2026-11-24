#include "../netrelay/log_privacy.h"
#include <cstdio>

int main()
{
    static const struct { const char *in, *out; } t[] = {
        { "[pm_net] -> FRIEND 76561190000001234 0 Some Body", "" },
        { "[pm_net] -> FRIENDS_END", "[pm_net] -> FRIENDS_END" },
        { "[pm_net] -> MEMBER 76561190000001234 1 Some Body", "[pm_net] -> MEMBER id-1234 1" },
        { "[pm_net] -> ME 76561190000001234 Some 12 Body", "[pm_net] -> ME id-1234" },
        { "[pm_net] -> WATCHER_LEFT 76561190000001234", "[pm_net] -> WATCHER_LEFT id-1234" },
        { "[pm_net] -> LOBBY 109775245079853535 2 0 Some Body", "[pm_net] -> LOBBY 109775245079853535 2 0" },
        { "[pm_net] -> MEMBER 76561190000001234 1", "[pm_net] -> MEMBER id-1234 1" },
        { "[pm_net] <- INVITE_TO 76561190000001234", "[pm_net] <- INVITE_TO id-1234" },
        { "[pm_net] Steam running as Some (x) Body (76561190000001234)", "[pm_net] Steam running as (id-1234)" },
        { "Caching Steam ID:  76561190000001234 [API loaded no]", "Caching Steam ID:  id-1234 [API loaded no]" },
        { "[pm_net] game closed (12345 bytes sent)", "[pm_net] game closed (12345 bytes sent)" },
        { "", "" },
    };
    int bad = 0;
    for (const auto& c : t)
        if (logprivacy::Scrub(c.in) != c.out)
            std::printf("FAIL '%s' -> '%s'\n", c.in, logprivacy::Scrub(c.in).c_str()), bad++;
    std::printf("log_privacy: %d of %zu failed\n", bad, sizeof(t) / sizeof(t[0]));
    return bad != 0;
}
