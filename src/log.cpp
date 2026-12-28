#include "log.h"
#include <commctrl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <deque>
#include <vector>

namespace
{
    const size_t MaxEntries = 5000;          // em memória / na janela
    const DWORD MaxFileSize = 1024 * 1024;   // depois disso vira MuStart.log.old

    struct Entry
    {
        std::wstring time;
        LogLevel level;
        std::wstring app, message;
    };

    std::wstring g_file;
    std::deque<Entry> g_entries;
    std::vector<size_t> g_view;              // índices visíveis com o filtro atual
    HWND g_window, g_list, g_filter, g_open, g_clear;
    int g_dpi = 96;

    const wchar_t* LevelName(LogLevel level)
    {
        return level == LogLevel::Error ? L"Erro" : level == LogLevel::Warning ? L"Aviso" : L"Info";
    }

    int Scale(int value) { return MulDiv(value, g_dpi, 96); }

    std::string ToUtf8(const std::wstring& w)
    {
        if (w.empty()) return "";
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }

    std::wstring Clean(std::wstring text)
    {
        for (wchar_t& c : text)
            if (c == L'\t' || c == L'\r' || c == L'\n') c = L' ';
        return text;
    }

    void Push(const Entry& entry)
    {
        g_entries.push_back(entry);
        if (g_entries.size() > MaxEntries) g_entries.pop_front();
    }

    // Carrega o histórico: data<TAB>tipo<TAB>aplicativo<TAB>mensagem
    void Load()
    {
        HANDLE h = CreateFileW(g_file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;

        std::string data;
        char buffer[4096];
        DWORD read = 0;
        while (data.size() < 2 * MaxFileSize && ReadFile(h, buffer, sizeof(buffer), &read, nullptr) && read > 0)
            data.append(buffer, read);
        CloseHandle(h);
        if (data.empty()) return;

        int n = MultiByteToWideChar(CP_UTF8, 0, data.data(), (int)data.size(), nullptr, 0);
        std::wstring text(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, data.data(), (int)data.size(), &text[0], n);

        size_t start = 0;
        while (start < text.size())
        {
            size_t end = text.find(L'\n', start);
            if (end == std::wstring::npos) end = text.size();
            std::wstring line = text.substr(start, end - start);
            start = end + 1;
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (!line.empty() && line.front() == 0xFEFF) line.erase(0, 1);

            size_t a = line.find(L'\t');
            size_t b = a == std::wstring::npos ? a : line.find(L'\t', a + 1);
            size_t c = b == std::wstring::npos ? b : line.find(L'\t', b + 1);
            if (c == std::wstring::npos) continue;

            std::wstring level = line.substr(a + 1, b - a - 1);
            Push({ line.substr(0, a),
                   level == L"Erro" ? LogLevel::Error : level == L"Aviso" ? LogLevel::Warning : LogLevel::Info,
                   line.substr(b + 1, c - b - 1), line.substr(c + 1) });
        }
    }

    void Write(const Entry& e)
    {
        WIN32_FILE_ATTRIBUTE_DATA info;
        if (GetFileAttributesExW(g_file.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > MaxFileSize)
            MoveFileExW(g_file.c_str(), (g_file + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);

        HANDLE h = CreateFileW(g_file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;   // sem permissão na pasta: o log fica só na janela

        std::string line = ToUtf8(e.time + L"\t" + LevelName(e.level) + L"\t" + e.app + L"\t" + e.message + L"\r\n");
        DWORD written = 0;
        WriteFile(h, line.data(), (DWORD)line.size(), &written, nullptr);
        CloseHandle(h);
    }

    void Refresh()
    {
        if (!g_window) return;
        int filter = (int)SendMessageW(g_filter, CB_GETCURSEL, 0, 0);

        // Só acompanha o fim da lista se o usuário já estiver nele
        int count = ListView_GetItemCount(g_list);
        bool atEnd = count == 0 || ListView_GetTopIndex(g_list) + ListView_GetCountPerPage(g_list) >= count;

        g_view.clear();
        for (size_t i = 0; i < g_entries.size(); i++)
        {
            LogLevel level = g_entries[i].level;
            if (filter == 1 && level == LogLevel::Info) continue;
            if (filter == 2 && level != LogLevel::Error) continue;
            g_view.push_back(i);
        }
        ListView_SetItemCountEx(g_list, (int)g_view.size(), LVSICF_NOSCROLL);
        if (atEnd && !g_view.empty()) ListView_EnsureVisible(g_list, (int)g_view.size() - 1, FALSE);
        InvalidateRect(g_list, nullptr, FALSE);
    }

    void Layout()
    {
        RECT rc;
        GetClientRect(g_window, &rc);
        int m = Scale(8), h = Scale(24), w = Scale(100);
        MoveWindow(g_filter, m, m, Scale(160), Scale(200), TRUE);
        MoveWindow(g_clear, rc.right - m - w, m, w, h, TRUE);
        MoveWindow(g_open, rc.right - 2 * (m + w), m, w, h, TRUE);
        MoveWindow(g_list, 0, h + 2 * m, rc.right, rc.bottom - h - 2 * m, TRUE);

        GetClientRect(g_list, &rc);
        int fixed = Scale(130) + Scale(60) + Scale(140);
        ListView_SetColumnWidth(g_list, 3, rc.right - fixed > Scale(200) ? rc.right - fixed : Scale(200));
    }

    LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_SIZE:
            if (g_list) Layout();
            return 0;

        case WM_GETMINMAXINFO:
            ((MINMAXINFO*)lParam)->ptMinTrackSize = { Scale(460), Scale(240) };
            return 0;

        case WM_COMMAND:
            if ((HWND)lParam == g_filter && HIWORD(wParam) == CBN_SELCHANGE) Refresh();
            else if ((HWND)lParam == g_open) ShellExecuteW(hwnd, L"open", g_file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else if ((HWND)lParam == g_clear)
            {
                if (MessageBoxW(hwnd, L"Apagar todo o histórico de logs?", L"Pergunta", MB_YESNO | MB_ICONQUESTION) == IDYES)
                {
                    g_entries.clear();
                    DeleteFileW(g_file.c_str());
                    DeleteFileW((g_file + L".old").c_str());
                    Refresh();
                }
            }
            else if (LOWORD(wParam) == IDCANCEL) DestroyWindow(hwnd);
            return 0;

        case WM_NOTIFY:
        {
            NMHDR* header = (NMHDR*)lParam;
            if (header->hwndFrom != g_list) break;

            if (header->code == LVN_GETDISPINFOW)
            {
                LVITEMW& item = ((NMLVDISPINFOW*)lParam)->item;
                if ((item.mask & LVIF_TEXT) && item.iItem >= 0 && item.iItem < (int)g_view.size())
                {
                    const Entry& e = g_entries[g_view[item.iItem]];
                    const wchar_t* text = item.iSubItem == 0 ? e.time.c_str() : item.iSubItem == 1 ? LevelName(e.level)
                                        : item.iSubItem == 2 ? e.app.c_str() : e.message.c_str();
                    lstrcpynW(item.pszText, text, item.cchTextMax);
                }
            }
            else if (header->code == NM_CUSTOMDRAW)
            {
                NMLVCUSTOMDRAW* draw = (NMLVCUSTOMDRAW*)lParam;
                if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT && draw->nmcd.dwItemSpec < g_view.size())
                {
                    LogLevel level = g_entries[g_view[draw->nmcd.dwItemSpec]].level;
                    if (level == LogLevel::Error) draw->clrText = RGB(178, 34, 34);
                    else if (level == LogLevel::Warning) draw->clrText = RGB(156, 101, 0);
                }
                return CDRF_DODEFAULT;
            }
            break;
        }

        case WM_DESTROY:
            g_window = g_list = nullptr;
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void LogInit(const std::wstring& file)
{
    g_file = file;
    Load();
}

void Log(LogLevel level, const std::wstring& app, const std::wstring& message)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t time[32];
    swprintf_s(time, L"%02d/%02d/%04d %02d:%02d:%02d", t.wDay, t.wMonth, t.wYear, t.wHour, t.wMinute, t.wSecond);

    Entry entry = { time, level, Clean(app), Clean(message) };
    Push(entry);
    Write(entry);
    Refresh();
}

HWND LogWindow() { return g_window; }

void ShowLogWindow(HWND owner, HINSTANCE instance, HFONT font, int dpi)
{
    if (g_window)
    {
        ShowWindow(g_window, SW_RESTORE);
        SetForegroundWindow(g_window);
        return;
    }
    g_dpi = dpi;

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = Proc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"MuStartLog";
    RegisterClassExW(&wc);               // falha inofensiva se já registrada

    g_window = CreateWindowExW(0, wc.lpszClassName, L"MuStart - Logs", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, Scale(760), Scale(420), owner, nullptr, instance, nullptr);

    auto child = [&](const wchar_t* cls, const wchar_t* text, DWORD style) {
        HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | style, 0, 0, 0, 0, g_window, nullptr, instance, nullptr);
        SendMessageW(h, WM_SETFONT, (WPARAM)font, FALSE);
        return h;
    };
    g_filter = child(L"COMBOBOX", L"", CBS_DROPDOWNLIST);
    for (const wchar_t* item : { L"Todos os eventos", L"Avisos e erros", L"Somente erros" })
        SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)item);
    SendMessageW(g_filter, CB_SETCURSEL, 0, 0);
    g_open = child(L"BUTTON", L"Abrir arquivo", 0);
    g_clear = child(L"BUTTON", L"Limpar", 0);

    g_list = child(WC_LISTVIEWW, L"", LVS_REPORT | LVS_OWNERDATA | LVS_SINGLESEL | LVS_NOSORTHEADER);
    SetWindowTheme(g_list, L"Explorer", nullptr);
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);

    const struct { const wchar_t* title; int width; } columns[] = {
        { L"Data e hora", 130 }, { L"Tipo", 60 }, { L"Aplicativo", 140 }, { L"Evento", 400 } };
    for (int i = 0; i < 4; i++)
    {
        LVCOLUMNW c = {};
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.cx = Scale(columns[i].width);
        c.pszText = const_cast<wchar_t*>(columns[i].title);
        ListView_InsertColumn(g_list, i, &c);
    }

    Layout();
    Refresh();
    if (!g_view.empty()) ListView_EnsureVisible(g_list, (int)g_view.size() - 1, FALSE);
    ShowWindow(g_window, SW_SHOW);
}
