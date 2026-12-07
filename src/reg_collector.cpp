#include "reg_collector.h"
#include "session.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <sddl.h>

#include <iostream>
#include <fstream>
#include <vector>
#include <set>
#include <string>
#include <thread>
#include <atomic>

#pragma comment(lib, "advapi32.lib")

namespace
{
    constexpr size_t POOL_SIZE = 64;
    constexpr DWORD  REG_WAIT_MS = 2000;
    const DWORD      REG_FILTER = REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME;

    struct PoolEntry
    {
        std::wstring path;
        HKEY         hKey;      // nullptr, если ключ не открылся
        HANDLE       hEvent;    // ВСЕГДА валидный (CreateEventW)
        bool         bound;     // true, если hKey != nullptr и RegNotifyChangeKeyValue повешен
    };

    struct Pool
    {
        std::vector<PoolEntry> entries;
        HANDLE                 handles[POOL_SIZE];  // всегда валидные, без NULL
        std::thread            th;
    };

    std::vector<Pool> g_pools;

    // ---------- SID текущего пользователя ----------

    std::wstring GetCurrentUserSid()
    {
        HANDLE hToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
        {
            return L"";
        }

        DWORD len = 0;
        GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
        if (len == 0)
        {
            CloseHandle(hToken);
            return L"";
        }

        std::vector<BYTE> buf(len);
        if (!GetTokenInformation(hToken, TokenUser, buf.data(), len, &len))
        {
            CloseHandle(hToken);
            return L"";
        }

        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR sidStr = nullptr;
        if (!ConvertSidToStringSidW(tu->User.Sid, &sidStr))
        {
            CloseHandle(hToken);
            return L"";
        }

        std::wstring s(sidStr);
        LocalFree(sidStr);
        CloseHandle(hToken);
        return s;
    }

    // HKCU / HKCU\... -> HKEY_USERS\<SID> / HKEY_USERS\<SID>\...
    std::wstring ExpandHkcu(const std::wstring& path, const std::wstring& sid)
    {
        if (sid.empty())
        {
            return path;
        }

        static const std::wstring hkcu = L"HKCU";
        static const std::wstring hkcuSlash = L"HKCU\\";

        if (path == hkcu)
        {
            return L"HKEY_USERS\\" + sid;
        }
        if (path.rfind(hkcuSlash, 0) == 0)
        {
            return L"HKEY_USERS\\" + sid + path.substr(hkcu.size());
        }
        return path;
    }

    // ---------- Чтение reg.txt с дедупом до SID ----------

    std::vector<std::wstring> ReadRegFile(const std::wstring& path)
    {
        std::vector<std::wstring> result;
        std::set<std::wstring> seen;

        // std::ifstream в MinGW не принимает std::wstring — конвертируем в UTF-8.
        std::string narrowPath = WcharToUtf8(path);

        std::ifstream f(narrowPath);
        if (!f.is_open())
        {
            std::wcout << L"[reg] cannot open " << path << L"\n";
            return result;
        }

        std::string line;
        while (std::getline(f, line))
        {
            // обрезаем \r
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            {
                line.pop_back();
            }
            if (line.empty())
            {
                continue;
            }

            std::wstring wline = Utf8ToWchar(line);
            if (!seen.insert(wline).second)
            {
                std::wcout << L"[reg] duplicate: " << wline << L"\n";
                continue;
            }
            result.push_back(wline);
        }

        return result;
    }

    // ---------- Разбор полного пути и открытие ключа ----------

    HKEY OpenKeyByFullPath(const std::wstring& path)
    {
        struct Root
        {
            const wchar_t* name;
            HKEY           handle;
        };
        static const Root roots[] =
        {
            { L"HKEY_CURRENT_USER",  HKEY_CURRENT_USER  },
            { L"HKCU",               HKEY_CURRENT_USER  },
            { L"HKEY_LOCAL_MACHINE", HKEY_LOCAL_MACHINE },
            { L"HKLM",               HKEY_LOCAL_MACHINE },
            { L"HKEY_USERS",         HKEY_USERS         },
            { L"HKU",                HKEY_USERS         },
            { L"HKEY_CLASSES_ROOT",  HKEY_CLASSES_ROOT  },
            { L"HKCR",               HKEY_CLASSES_ROOT  },
        };

        for (const auto& r : roots)
        {
            std::wstring prefix = r.name;
            if (path == prefix)
            {
                HKEY h = nullptr;
                if (RegOpenKeyExW(r.handle, L"", 0, KEY_NOTIFY, &h) == ERROR_SUCCESS)
                {
                    return h;
                }
                return nullptr;
            }
            if (path.rfind(prefix + L"\\", 0) == 0)
            {
                std::wstring sub = path.substr(prefix.size() + 1);
                HKEY h = nullptr;
                if (RegOpenKeyExW(r.handle, sub.c_str(), 0, KEY_NOTIFY, &h) == ERROR_SUCCESS)
                {
                    return h;
                }
                return nullptr;
            }
        }
        return nullptr;
    }

    // ---------- Создание event для слота (всегда) ----------

    bool CreateEntryEvent(PoolEntry& e)
    {
        e.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        return e.hEvent != nullptr;
    }

    // ---------- Попытка привязать ключ к уже существующему event ----------

    bool TryBindKey(PoolEntry& e)
    {
        if (e.bound)
        {
            return true;
        }
        if (!e.hEvent)
        {
            return false;
        }

        HKEY hKey = OpenKeyByFullPath(e.path);
        if (!hKey)
        {
            return false;
        }

        LONG rc = RegNotifyChangeKeyValue(hKey, TRUE, REG_FILTER, e.hEvent, TRUE);
        if (rc != ERROR_SUCCESS)
        {
            RegCloseKey(hKey);
            return false;
        }

        e.hKey = hKey;
        e.bound = true;
        return true;
    }

    // ---------- Формирование события ----------

    void PushRegEvent(const std::wstring& path)
    {
        std::string id = std::to_string(NextId());
        std::string ft = FileTimeNow();
        std::string type = "2";
        std::string stroka = CsvEscape(WcharToUtf8(path));
        std::string dop = "null";

        std::string line = id + "," + ft + "," + type + "," + stroka + "," + dop;
        PushEvent(std::move(line));
    }

    // ---------- Поток пула ----------

    void PoolThread(Pool* pool)
    {
        while (!SessionStopRequested())
        {
            DWORD r = WaitForMultipleObjects((DWORD)POOL_SIZE, pool->handles,
                                             FALSE, REG_WAIT_MS);
            if (r == WAIT_TIMEOUT)
            {
                // пробуем привязать «мёртвые» слоты (ключ мог появиться)
                for (size_t i = 0; i < pool->entries.size(); ++i)
                {
                    auto& e = pool->entries[i];
                    if (!e.bound)
                    {
                        TryBindKey(e);
                    }
                }
                continue;
            }

            if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + POOL_SIZE)
            {
                size_t idx = r - WAIT_OBJECT_0;

                // слот может быть «пустым» (последний пул неполный) — там нет entry
                if (idx >= pool->entries.size())
                {
                    continue;
                }

                auto& e = pool->entries[idx];
                if (!e.bound)
                {
                    continue;
                }

                ResetEvent(e.hEvent);
                RegNotifyChangeKeyValue(e.hKey, TRUE, REG_FILTER, e.hEvent, TRUE);

                PushRegEvent(e.path);
                continue;
            }

            std::cout << "[reg] WaitForMultipleObjects failed: " << GetLastError() << "\n";
            break;
        }

        // cleanup
        for (auto& e : pool->entries)
        {
            if (e.hKey)
            {
                RegCloseKey(e.hKey);
                e.hKey = nullptr;
            }
            if (e.hEvent)
            {
                CloseHandle(e.hEvent);
                e.hEvent = nullptr;
            }
        }
        for (size_t j = 0; j < POOL_SIZE; ++j)
        {
            if (j >= pool->entries.size() && pool->handles[j])
            {
                CloseHandle(pool->handles[j]);
                pool->handles[j] = nullptr;
            }
        }
    }

} // anonymous namespace

// ---------- Публичный интерфейс ----------

void RegInit(const std::wstring& regFilePath)
{
    auto rawPaths = ReadRegFile(regFilePath);
    if (rawPaths.empty())
    {
        std::cout << "[reg] no keys to monitor\n";
        return;
    }

    std::wstring sid = GetCurrentUserSid();
    if (sid.empty())
    {
        std::cout << "[reg] warning: cannot get current user SID, using HKCU as is\n";
    }
    else
    {
        std::wcout << L"[user] SID: " << sid << L"\n";
    }

    std::vector<std::wstring> paths;
    paths.reserve(rawPaths.size());
    for (auto& raw : rawPaths)
    {
        paths.push_back(ExpandHkcu(raw, sid));
    }

    size_t poolCount = (paths.size() + POOL_SIZE - 1) / POOL_SIZE;
    std::cout << "[reg] keys=" << paths.size()
              << " pools=" << poolCount << "\n";

    g_pools.resize(poolCount);

    for (size_t p = 0; p < poolCount; ++p)
    {
        Pool& pool = g_pools[p];
        size_t begin = p * POOL_SIZE;
        size_t end = (std::min)(begin + POOL_SIZE, paths.size());

        for (size_t i = begin; i < end; ++i)
        {
            PoolEntry e;
            e.path = paths[i];
            e.hKey = nullptr;
            e.hEvent = nullptr;
            e.bound = false;

            if (!CreateEntryEvent(e))
            {
                std::cout << "[reg] CreateEvent failed for: "
                          << WcharToUtf8(e.path) << "\n";
                continue;
            }

            TryBindKey(e);
            pool.entries.push_back(e);
        }

        // фиксированный массив handles: все 64 слота валидны
        for (size_t j = 0; j < POOL_SIZE; ++j)
        {
            if (j < pool.entries.size())
            {
                pool.handles[j] = pool.entries[j].hEvent;
            }
            else
            {
                // пустой слот последнего пула — тоже создаём event,
                // чтобы handles[j] был валиден
                pool.handles[j] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            }
        }
    }

    for (auto& p : g_pools)
    {
        p.th = std::thread(PoolThread, &p);
    }
}

void RegShutdown()
{
    for (auto& p : g_pools)
    {
        if (p.th.joinable())
        {
            p.th.join();
        }
    }
    g_pools.clear();
}