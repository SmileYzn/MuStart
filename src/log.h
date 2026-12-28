// Registro de eventos: grava em MuStart.log e mostra na janela de logs.
#pragma once
#include <windows.h>
#include <string>

enum class LogLevel { Info, Warning, Error };

void LogInit(const std::wstring& file);
void Log(LogLevel level, const std::wstring& app, const std::wstring& message);
void ShowLogWindow(HWND owner, HINSTANCE instance, HFONT font, int dpi);
HWND LogWindow();   // nullptr se fechada
