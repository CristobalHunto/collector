#include "process_collector.h"
#include "session.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winternl.h>
#include <objbase.h>
#include <ntstatus.h>

#include <iostream>
#include <map>
#include <unordered_set>
#include <vector>
#include <string>
#include <cstdio>

#pragma comment(lib, "ntdll.lib")

typedef NTSTATUS(NTAPI *PFN_NtQuerySystemInformation)(
    SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);

typedef NTSTATUS(NTAPI *PFN_NtQueryInformationProcess)(
    HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);

static const PROCESSINFOCLASS ProcessCommandLineInfo = (PROCESSINFOCLASS)60;

namespace process_collector
{

    namespace
    {

        constexpr int TYPE_PROC = 1;

        // PID -> createTime (что уже видели, включая baseline)
        std::map<DWORD, FILETIME> g_known;

        // ---------- Утилиты ----------

        bool FileTimeEqual(const FILETIME &a, const FILETIME &b)
        {
            return a.dwLowDateTime == b.dwLowDateTime &&
                   a.dwHighDateTime == b.dwHighDateTime;
        }

        std::string JsonEscape(const std::string &s)
        {
            std::string r;
            r.reserve(s.size() + 8);
            for (unsigned char c : s)
            {
                switch (c)
                {
                case '"':  r += "\\\""; break;
                case '\\': r += "\\\\"; break;
                case '\n': r += "\\n";  break;
                case '\r': r += "\\r";  break;
                case '\t': r += "\\t";  break;
                default:
                    if (c < 0x20)
                    {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        r += buf;
                    }
                    else
                    {
                        r += (char)c;
                    }
                }
            }
            return r;
        }

        // ---------- NtQueryInformationProcess для командной строки ----------

        std::wstring GetCommandLine(DWORD pid)
        {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!h)
            {
                return L"";
            }

            static auto pNtQuery = (PFN_NtQueryInformationProcess)GetProcAddress(
                GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
            if (!pNtQuery)
            {
                CloseHandle(h);
                return L"";
            }

            ULONG size = 0;
            NTSTATUS st = pNtQuery(h, ProcessCommandLineInfo, nullptr, 0, &size);
            if (st != STATUS_INFO_LENGTH_MISMATCH)
            {
                CloseHandle(h);
                return L"";
            }

            std::vector<BYTE> buf(size);
            st = pNtQuery(h, ProcessCommandLineInfo, buf.data(), size, &size);
            CloseHandle(h);
            if (st != 0)
            {
                return L"";
            }

            UNICODE_STRING *us = reinterpret_cast<UNICODE_STRING *>(buf.data());
            return std::wstring(us->Buffer, us->Length / sizeof(WCHAR));
        }

        // ---------- Снимок процессов ----------

        struct ProcSnapshot
        {
            DWORD pid;
            FILETIME createTime;
        };

        std::vector<ProcSnapshot> SnapshotProcesses()
        {
            static auto pNtQuery = (PFN_NtQuerySystemInformation)GetProcAddress(
                GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
            if (!pNtQuery)
            {
                return {};
            }

            ULONG size = 0;
            NTSTATUS st = pNtQuery(SystemProcessInformation, nullptr, 0, &size);
            if (st != STATUS_INFO_LENGTH_MISMATCH)
            {
                return {};
            }

            std::vector<BYTE> buf;
            for (int attempt = 0; attempt < 5; ++attempt)
            {
                buf.resize(size);
                st = pNtQuery(SystemProcessInformation, buf.data(), size, nullptr);
                if (st == 0)
                {
                    break;
                }
                if (st != STATUS_INFO_LENGTH_MISMATCH)
                {
                    return {};
                }
                size = size * 3 / 2 + 65536;
            }
            if (st != 0)
            {
                return {};
            }

            std::vector<ProcSnapshot> result;
            auto *spi = reinterpret_cast<SYSTEM_PROCESS_INFORMATION *>(buf.data());
            while (true)
            {
                DWORD pid = (DWORD)(ULONG_PTR)spi->UniqueProcessId;
                if (pid != 0 && pid != 4)
                {
                    FILETIME ct = {};
                    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                    if (h)
                    {
                        FILETIME e, k, u;
                        if (GetProcessTimes(h, &ct, &e, &k, &u))
                        {
                            result.push_back({pid, ct});
                        }
                        CloseHandle(h);
                    }
                }
                if (spi->NextEntryOffset == 0)
                {
                    break;
                }
                spi = reinterpret_cast<SYSTEM_PROCESS_INFORMATION *>(
                    (BYTE *)spi + spi->NextEntryOffset);
            }
            return result;
        }

    } // anonymous namespace

    // ---------- Публичный интерфейс ----------

    void SnapshotBaseline()
    {
        g_known.clear();
        auto snap = SnapshotProcesses();
        for (auto &p : snap)
        {
            g_known[p.pid] = p.createTime;
        }
    }

    std::vector<std::string> Scan()
    {
        std::vector<std::string> out;
        auto snapshot = SnapshotProcesses();

        std::unordered_set<DWORD> seen;

        for (auto &p : snapshot)
        {
            seen.insert(p.pid);

            auto it = g_known.find(p.pid);
            bool isNew = (it == g_known.end()) ||
                         !FileTimeEqual(it->second, p.createTime);

            if (!isNew)
            {
                continue;
            }

            g_known[p.pid] = p.createTime;

            std::wstring cmdW = GetCommandLine(p.pid);
            std::string cmd = WcharToUtf8(cmdW);
            bool cmdMissing = cmd.empty();

            std::string id = std::to_string(NextId());
            std::string ft = FileTimeToString(p.createTime);
            std::string type = std::to_string(TYPE_PROC);

            std::string stroka = CsvEscape(cmd);

            std::string dop = "{\"pid\":" + std::to_string(p.pid) +
                              ",\"createTime\":" + ft +
                              ",\"cmdline_missing\":" + (cmdMissing ? "true" : "false") +
                              "}";

            std::string line = id + "," + ft + "," + type + "," +
                               stroka + "," + CsvEscape(dop);
            out.push_back(std::move(line));
        }

        for (auto it = g_known.begin(); it != g_known.end();)
        {
            if (seen.count(it->first) == 0)
            {
                it = g_known.erase(it);
            }
            else
            {
                ++it;
            }
        }

        return out;
    }

} // namespace process_collector