// Persistência: lista de aplicativos (XML ao lado do .exe) e opções (registro).
#pragma once
#include <windows.h>
#include <string>
#include <vector>

struct AppEntry
{
    bool run = false;
    std::wstring name;           // opcional; vazio = nome do arquivo
    std::wstring path;
    std::wstring params;
};

enum class WindowMode { Show, Hide, Minimize };

struct Settings
{
    int checkInterval = 10000;   // ms
    int startDelay = 1000;       // ms
    WindowMode mode = WindowMode::Show;
};

enum class LoadResult { Ok, Missing, Invalid };

LoadResult LoadList(const std::wstring& file, std::vector<AppEntry>& list);
bool SaveList(const std::wstring& file, const std::vector<AppEntry>& list);

Settings LoadSettings();
bool SaveSettings(const Settings& settings);
