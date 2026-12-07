#pragma once

#include <string>
#include <vector>

// Интерфейс модуля сбора процессов.
// При старте вызывается SnapshotBaseline() — запоминает текущие PID+createTime,
// но ничего не отправляет. Далее — цикл Scan() каждые SCAN_INTERVAL_MS:
// новые процессы (включая PID reuse) формируют тело пакета и кладутся в очередь.
namespace process_collector
{

    // Вызывается один раз в ScannerThread до первого Scan().
    void SnapshotBaseline();

    // Один тик сканирования. Возвращает вектор готовых тел пакетов
    // (без session_id, без '\n') — их надо положить в общую очередь отправки.
    // Формат: id,FILETIME,type,строка,дополнение
    //   type = 1 (proc)
    //   строка = командная строка (CSV-экранированная)
    //   дополнение = JSON с pid, createTime, cmdline_missing
    std::vector<std::string> Scan();

} // namespace process_collector