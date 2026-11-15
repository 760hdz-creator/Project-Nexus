// Launcher updates from the forge (Forgejo releases of 8gramlabs/Project-Nexus, public, no login).
// Check: GET /api/v1/repos/<repo>/releases/latest -> tag_name ("v0.1.1"), body (notes), and the
// ProjectNexus-Setup-*.exe asset. Update: download that installer to %TEMP% (progress), run it silently
// into the same folder (/MERGETASKS=!buildtools: no admin prompt), the launcher quits; the installer
// starts the new launcher. Games built by an older version then show "rebuild" (VERSION stamp).
// Windows: WinHTTP. Linux: the check runs curl; the update opens the release page (asset ProjectNexus-Linux-*.tar.gz)
// in the browser, the player unpacks it over the old folder.
#pragma once
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

namespace upd
{
    constexpr const wchar_t* kHost = L"git.8gramlabs.com";
    constexpr const char* kRepo = "8gramlabs/Project-Nexus";
#ifdef _WIN32
    constexpr const char* kAsset = "ProjectNexus-Setup"; // installer asset name prefix (.exe)
    constexpr const char* kAssetExt = ".exe";
#else
    constexpr const char* kAsset = "ProjectNexus-Linux"; // release tarball name prefix
    constexpr const char* kAssetExt = ".tar.gz";
#endif

    // Dev/testing only: PM_UPDATE_REPO=<owner/repo>, PM_UPDATE_ASSET=<asset prefix>.
    inline std::string Env(const char* k, const char* def)
    {
        const char* v = std::getenv(k);
        return v && *v ? v : def;
    }
    constexpr const char* kReleasesPage = "https://git.8gramlabs.com/8gramlabs/Project-Nexus/releases";

    // "v0.1.10" / "0.1.10" -> {0,1,10}; compare numerically.
    inline std::vector<int> ParseVersion(std::string s)
    {
        std::vector<int> v;
        size_t i = s.find_first_of("0123456789");
        while (i < s.size() && isdigit((unsigned char)s[i]))
        {
            int n = 0;
            while (i < s.size() && isdigit((unsigned char)s[i]))
                n = n * 10 + (s[i++] - '0');
            v.push_back(n);
            if (i < s.size() && s[i] == '.')
                i++;
            else
                break;
        }
        return v;
    }

    inline bool Newer(const std::string& a, const std::string& b) // a > b
    {
        auto x = ParseVersion(a), y = ParseVersion(b);
        x.resize((std::max)(x.size(), y.size())), y.resize(x.size());
        return x > y;
    }

    // Value of the first "key": "<string>" at or after pos (JSON string unescaped; \uXXXX ASCII only).
    inline std::string JsonString(const std::string& j, const std::string& key, size_t pos = 0, size_t* end = nullptr)
    {
        size_t k = j.find("\"" + key + "\"", pos);
        if (k == std::string::npos)
            return {};
        size_t q = j.find('"', j.find(':', k) + 1);
        if (q == std::string::npos)
            return {};
        std::string out;
        size_t i = q + 1;
        for (; i < j.size() && j[i] != '"'; i++)
        {
            if (j[i] != '\\' || i + 1 >= j.size())
            {
                out += j[i];
                continue;
            }
            char c = j[++i];
            if (c == 'n') out += '\n';
            else if (c == 't') out += ' ';
            else if (c == 'r') {}
            else if (c == 'u' && i + 4 < j.size())
            {
                int cp = std::stoi(j.substr(i + 1, 4), nullptr, 16);
                out += cp < 128 ? char(cp) : '?';
                i += 4;
            }
            else out += c;
        }
        if (end)
            *end = i;
        return out;
    }

    struct Updater
    {
        enum State { Idle, Checking, UpToDate, Available, Downloading, Ready, Failed };
        std::atomic<int> state{ Idle };
        std::atomic<int64_t> got{ 0 }, total{ 0 };
        std::mutex m;
        std::string current, latest, notes, assetUrl, error; // guarded by m
        std::filesystem::path installer;
        std::thread worker;

        ~Updater() { if (worker.joinable()) worker.join(); }

        void Check()
        {
            if (state == Checking || state == Downloading)
                return;
            if (worker.joinable())
                worker.join();
            state = Checking;
            worker = std::thread([this] { DoCheck(); });
        }

        void Download()
        {
            if (state != Available)
                return;
            if (worker.joinable())
                worker.join();
            state = Downloading;
            got = 0, total = 0;
            worker = std::thread([this] { DoDownload(); });
        }

        // Runs the downloaded installer silently into root; caller then quits the launcher.
        bool RunInstaller(const std::filesystem::path& root, std::string& err)
        {
#ifdef _WIN32
            std::wstring cmd = L"\"" + installer.wstring() + L"\" /SILENT /SUPPRESSMSGBOXES /NORESTART /CLOSEAPPLICATIONS /MERGETASKS=\"!buildtools\" /DIR=\"" +
                               root.wstring() + L"\"";
            STARTUPINFOW si{ sizeof(si) };
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
            {
                err = "Could not start the installer (error " + std::to_string(GetLastError()) + ").";
                return false;
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
#else
            err = "Updates are Windows only for now.";
            return false;
#endif
        }

    private:
        void Fail(const std::string& e)
        {
            std::lock_guard<std::mutex> l(m);
            error = e;
            state = Failed;
        }

#ifdef _WIN32
        // GET https://host + path (or a full https URL; redirects followed). Body to `out` or file `to`.
        bool Get(const std::wstring& url, std::string* out, const std::filesystem::path* to, int& status)
        {
            URL_COMPONENTS uc{ sizeof(uc) };
            wchar_t host[256] = {}, path[2048] = {};
            uc.lpszHostName = host, uc.dwHostNameLength = 256;
            uc.lpszUrlPath = path, uc.dwUrlPathLength = 2048;
            if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc))
                return false;
            HINTERNET s = WinHttpOpen(L"ProjectNexus-Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
            if (!s)
                return false;
            WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
            HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
            HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
            bool ok = r && WinHttpSendRequest(r, L"Accept: application/json\r\n", DWORD(-1), nullptr, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr);
            if (ok)
            {
                DWORD code = 0, len = sizeof(code);
                WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &len, nullptr);
                status = int(code);
                wchar_t cl[32] = {};
                DWORD clLen = sizeof(cl);
                if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, cl, &clLen, nullptr))
                    total = _wtoi64(cl);
                FILE* f = to && status == 200 ? _wfopen(to->c_str(), L"wb") : nullptr;
                std::vector<char> buf(1 << 16);
                DWORD n = 0;
                while (WinHttpReadData(r, buf.data(), DWORD(buf.size()), &n) && n)
                {
                    if (f)
                        fwrite(buf.data(), 1, n, f);
                    else if (out)
                        out->append(buf.data(), n);
                    got += n;
                }
                if (f)
                    fclose(f);
                ok = !to || f;
            }
            if (r) WinHttpCloseHandle(r);
            if (c) WinHttpCloseHandle(c);
            WinHttpCloseHandle(s);
            return ok;
        }

        bool GetJson(const std::string& path, std::string& body, int& status)
        {
            return Get(std::wstring(L"https://") + kHost + std::filesystem::path(path).wstring(), &body, nullptr, status);
        }
#else
        // curl (present on nearly every desktop Linux); last output line = HTTP status.
        bool GetJson(const std::string& path, std::string& body, int& status)
        {
            for (char c : path)
                if (!(isalnum((unsigned char)c) || std::string("/-_.").find(c) != std::string::npos))
                    return false; // the path goes into a shell command
            std::string cmd = "curl -sSL --max-time 20 -H 'Accept: application/json' -w '\\n%{http_code}' "
                              "'https://git.8gramlabs.com" + path + "' 2>/dev/null";
            FILE* p = popen(cmd.c_str(), "r");
            if (!p)
                return false;
            char buf[1 << 14];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), p)) > 0)
                body.append(buf, n);
            const int rc = pclose(p);
            size_t nl = body.rfind('\n');
            if (rc != 0 || nl == std::string::npos)
                return false;
            status = std::atoi(body.c_str() + nl + 1);
            body.resize(nl);
            return status > 0;
        }
#endif

        void DoCheck()
        {
            std::string body;
            int status = 0;
            std::string repo = Env("PM_UPDATE_REPO", kRepo), prefix = Env("PM_UPDATE_ASSET", kAsset);
            if (!GetJson("/api/v1/repos/" + repo + "/releases/latest", body, status))
                return Fail("Could not reach git.8gramlabs.com. Check your internet connection.");
            if (status == 404) // no release published yet
            {
                std::lock_guard<std::mutex> l(m);
                latest = current;
                state = UpToDate;
                return;
            }
            if (status != 200)
                return Fail("The update server answered " + std::to_string(status) + ".");
            std::string tag = JsonString(body, "tag_name"), url;
            for (size_t p = body.find("\"assets\""); p != std::string::npos;)
            {
                size_t e = 0;
                std::string u = JsonString(body, "browser_download_url", p, &e);
                if (u.empty())
                    break;
                const std::string ext = kAssetExt;
                if (u.find(prefix) != std::string::npos && u.size() > ext.size() && u.substr(u.size() - ext.size()) == ext)
                {
                    url = u;
                    break;
                }
                p = e;
            }
            std::lock_guard<std::mutex> l(m);
            latest = tag;
            notes = JsonString(body, "body");
            assetUrl = url;
            if (!Newer(tag, current))
                state = UpToDate;
            else if (url.empty())
                error = "Version " + tag + " has no installer attached yet.", state = Failed;
            else
                state = Available;
        }

#ifdef _WIN32
        void DoDownload()
        {
            std::string url, tag;
            {
                std::lock_guard<std::mutex> l(m);
                url = assetUrl, tag = latest;
            }
            wchar_t tmp[MAX_PATH];
            GetTempPathW(MAX_PATH, tmp);
            installer = std::filesystem::path(tmp) / ("ProjectNexus-Setup-" + tag + ".exe");
            int status = 0;
            if (!Get(std::filesystem::path(url).wstring(), nullptr, &installer, status) || status != 200)
                return Fail("Download failed (" + std::to_string(status) + "). Try again later.");
            state = Ready;
        }
#else
        // Linux: the browser downloads the tarball (the player unpacks it over this folder).
        void DoDownload()
        {
            std::system((std::string("xdg-open '") + kReleasesPage + "/latest' >/dev/null 2>&1 &").c_str());
            state = Available;
        }
#endif
    };
}
