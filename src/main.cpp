#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>

#include <string>
#include <thread>
#include <chrono>
#include <iostream>

#include "session.h"
#include "process_collector.h"
#include "reg_collector.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")

#define SCAN_INTERVAL_MS 100

static std::string g_sessionId;


static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT)
    {
        SessionRequestStop();
        return TRUE;
    }
    return FALSE;
}

static std::string GenerateGuid()
{
    GUID guid;
    if (FAILED(CoCreateGuid(&guid)))
    {
        return "";
    }
    wchar_t buf[40] = {};
    StringFromGUID2(guid, buf, 40);
    std::wstring w(buf);
    if (w.size() >= 2 && w.front() == L'{' && w.back() == L'}')
    {
        w = w.substr(1, w.size() - 2);
    }
    return std::string(w.begin(), w.end());
}

static void ScannerThread()
{
    process_collector::SnapshotBaseline();

    while (!SessionStopRequested())
    {
        auto lines = process_collector::Scan();
        for (auto &l : lines)
        {
            PushEvent(std::move(l));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(SCAN_INTERVAL_MS));
    }
}

static void SenderThread(const std::string &host, int port)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    while (!SessionStopRequested())
    {
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port);
        inet_pton(AF_INET, host.c_str(), &addr.sin_addr);

        if (connect(sock, (sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
        {
            closesocket(sock);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        std::string sidLine = g_sessionId + "\n";
        send(sock, sidLine.c_str(), (int)sidLine.size(), 0);

        while (!SessionStopRequested())
        {
            std::string line;
            if (!PopEvent(line))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            line += "\n";
            int sent = send(sock, line.c_str(), (int)line.size(), 0);
            if (sent == SOCKET_ERROR)
            {
                // не смогли отправить — возвращаем в очередь и рвём соединение
                PushEvent(line.substr(0, line.size() - 1));
                break;
            }
        }

        closesocket(sock);
        if (!SessionStopRequested())
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    WSACleanup();
}

int main(int argc, char *argv[])
{
    if (argc < 3)
    {
        std::cerr << "usage: collector <host> <port>\n";
        return 1;
    }
    std::string host = argv[1];
    int port = std::stoi(argv[2]);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    g_sessionId = GenerateGuid();
    std::cout << "session_id: " << g_sessionId << "\n";

    std::thread sender(SenderThread, host, port);
    std::thread scanner(ScannerThread);

    // Реестр стартует после процессов, чтобы baseline не пересекался.
    RegInit(L"reg.txt");

    // Ждём Ctrl+C
    std::cout << "running, Ctrl+C to stop\n";
    while (!SessionStopRequested())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    RegShutdown();
    if (scanner.joinable())
    {
        scanner.join();
    }
    if (sender.joinable())
    {
        sender.join();
    }

    CoUninitialize();
    return 0;
}