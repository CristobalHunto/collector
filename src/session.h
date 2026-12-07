#pragma once

#include <string>
#include <windows.h>
#include <cstdint>

// Общий модуль сессии: сквозной счётчик id, очередь отправки, флаг остановки,
// утилиты форматирования. Используется процессами, реестром и (позже) сетью.

// Флаг остановки: взводится по Ctrl+C / сигналу завершения.
// Все потоки (ScannerThread, PoolThread реестра) проверяют его.
bool SessionStopRequested();
void SessionRequestStop();

// Сквозной счётчик id, общий для всех событий сессии (proc, reg, net, ...).
uint64_t NextId();

// Очередь готовых тел пакетов (без session_id, без '\n').
void PushEvent(std::string body);
bool PopEvent(std::string& out);

// Утилиты.
std::string CsvEscape(const std::string& s);
std::string WcharToUtf8(const std::wstring& w);
std::wstring Utf8ToWchar(const std::string& s);
std::string FileTimeToString(const FILETIME& ft);   // FILETIME -> число строкой
std::string FileTimeNow();                          // текущее время -> число строкой