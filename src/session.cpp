#include "session.h"

#include <atomic>
#include <mutex>
#include <queue>
#include <vector>

namespace
{
    std::atomic<bool> g_stop{false};
    std::atomic<uint64_t> g_counter{0};

    std::mutex g_queueMutex;
    std::queue<std::string> g_sendQueue;
}

bool SessionStopRequested()
{
    return g_stop.load();
}

void SessionRequestStop()
{
    g_stop.store(true);
}

uint64_t NextId()
{
    return ++g_counter;
}

void PushEvent(std::string body)
{
    std::lock_guard<std::mutex> lk(g_queueMutex);
    g_sendQueue.push(std::move(body));
}

bool PopEvent(std::string& out)
{
    std::lock_guard<std::mutex> lk(g_queueMutex);
    if (g_sendQueue.empty())
    {
        return false;
    }
    out = std::move(g_sendQueue.front());
    g_sendQueue.pop();
    return true;
}

std::string CsvEscape(const std::string& s)
{
    bool need = s.find_first_of(",\"\n") != std::string::npos;
    if (!need)
    {
        return s;
    }
    std::string r = "\"";
    for (char c : s)
    {
        if (c == '"')
        {
            r += "\"\"";
        }
        else
        {
            r += c;
        }
    }
    r += "\"";
    return r;
}

std::string WcharToUtf8(const std::wstring& w)
{
    if (w.empty())
    {
        return "";
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                  nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                        out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWchar(const std::string& s)
{
    if (s.empty())
    {
        return L"";
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), len);
    return out;
}

std::string FileTimeToString(const FILETIME& ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return std::to_string(u.QuadPart);
}

std::string FileTimeNow()
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToString(ft);
}