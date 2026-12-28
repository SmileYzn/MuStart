// MuStart - inicia aplicativos e os reinicia se fecharem.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include "config.h"
#include "log.h"
#include "resource.h"

namespace
{
    const wchar_t* const AppName = L"MuStart";
    const wchar_t* const WindowClass = L"MuStartWindow";

    const UINT WM_APP_TRAY = WM_APP + 1;
    const UINT WM_APP_CRASH = WM_APP + 2;    // lParam = std::wstring* com o texto do aviso

    const UINT_PTR TIMER_CHECK = 1;          // verificação periódica
    const UINT_PTR TIMER_STEP = 2;           // fila de inicialização e espera de janelas
    const UINT_PTR TIMER_SECOND = 3;         // saídas, travamentos e tempo no ar

    enum Column { COL_RUN, COL_NAME, COL_STATUS, COL_UPTIME, COL_RESTARTS, COL_COUNT };

    struct Row : AppEntry
    {
        int id = 0;
        HANDLE process = nullptr;
        DWORD pid = 0;
        HWND window = nullptr;
        bool launching = false;
        bool awaitingWindow = false;
        ULONGLONG startedAt = 0;
        ULONGLONG idleAt = 0;
        int fastExits = 0;
        int restarts = 0;            // reinícios automáticos
        bool pendingRestart = false; // fechou sozinho e aguarda a verificação
        bool failed = false;
        bool hung = false;
    };

    HINSTANCE g_instance;
    HWND g_main, g_list, g_toolbar, g_status, g_edit;
    HFONT g_font;
    int g_dpi = 96;

    std::vector<Row> g_rows;
    Settings g_settings;
    std::wstring g_listFile;
    int g_nextId = 1;

    bool g_monitoring = false;               // equivalente ao timer de verificação ligado
    std::vector<int> g_queue;                // ids ainda por verificar neste ciclo
    int g_spacingId = 0;                     // id cujo atraso entre aplicativos está correndo
    ULONGLONG g_spacingStart = 0;
    bool g_busy = false;                     // evita reentrância enquanto um processo é criado

    int g_selRow = -1;
    int g_pressRow = -1;                     // linha onde o botão foi pressionado (arrastar)
    POINT g_pressPoint;
    bool g_dragging = false;
    int g_dropAt = -1;                       // posição de inserção durante o arraste
    HWND g_tip;
    int g_tipRow = -1;
    std::wstring g_tipText;

    bool g_tray = false;
    UINT g_taskbarCreated = 0;
    HICON g_icon;

    int Scale(int value) { return MulDiv(value, g_dpi, 96); }

    int FindRow(int id)
    {
        for (size_t i = 0; i < g_rows.size(); i++)
            if (g_rows[i].id == id) return (int)i;
        return -1;
    }

    bool Running(const Row& row) { return row.process != nullptr; }
    int RunningCount() { return (int)std::count_if(g_rows.begin(), g_rows.end(), Running); }
    int MarkedCount() { return (int)std::count_if(g_rows.begin(), g_rows.end(), [](const Row& r) { return r.run; }); }

    bool AnyVisible()
    {
        for (const Row& r : g_rows)
            if (r.process && r.window && IsWindowVisible(r.window)) return true;
        return false;
    }

    std::wstring FileName(const std::wstring& path)
    {
        size_t p = path.find_last_of(L"\\/");
        return p == std::wstring::npos ? path : path.substr(p + 1);
    }

    bool FileExists(const std::wstring& path)
    {
        DWORD a = GetFileAttributesW(path.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    int Ask(const wchar_t* text, const wchar_t* title, UINT flags)
    {
        return MessageBoxW(g_main, text, title, flags);
    }

    void Error(const wchar_t* text) { Ask(text, L"Erro", MB_OK | MB_ICONERROR); }

    std::wstring DisplayName(const Row& row) { return row.name.empty() ? FileName(row.path) : row.name; }

    void LogRow(LogLevel level, const Row& row, const std::wstring& message) { Log(level, DisplayName(row), message); }

    void LogMain(const std::wstring& message, LogLevel level = LogLevel::Info) { Log(level, AppName, message); }

    std::wstring Duration(ULONGLONG ms)
    {
        ULONGLONG s = ms / 1000;
        wchar_t text[48];
        if (s >= 86400) swprintf_s(text, L"%llud %02llu:%02llu:%02llu", s / 86400, s / 3600 % 24, s / 60 % 60, s % 60);
        else swprintf_s(text, L"%02llu:%02llu:%02llu", s / 3600, s / 60 % 60, s % 60);
        return text;
    }

    std::wstring SystemMessage(DWORD error)
    {
        wchar_t* text = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
            nullptr, error, 0, (LPWSTR)&text, 0, nullptr);
        std::wstring result = text ? text : L"erro desconhecido";
        LocalFree(text);
        while (!result.empty() && (result.back() == L'\n' || result.back() == L'\r' || result.back() == L' ')) result.pop_back();
        return result + L" (" + std::to_wstring(error) + L")";
    }

    // ---------------------------------------------------------------- Ícones

    enum Glyph { G_ADD, G_DELETE, G_DELALL, G_EXIT, G_START, G_STOP, G_SHOW, G_HIDE, G_PROPS, G_LOGS, G_COUNT };
    HBITMAP g_glyphs[G_COUNT];

    // Desenha um símbolo da fonte de ícones do Windows em um bitmap ARGB
    HBITMAP CreateGlyph(wchar_t glyph, COLORREF color, int size, const wchar_t* font)
    {
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = size;
        bi.bmiHeader.biHeight = -size;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;

        DWORD* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (!bitmap) { DeleteDC(dc); return nullptr; }

        HFONT f = CreateFontW(-(size - Scale(2)), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, font);
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        HGDIOBJ oldFont = SelectObject(dc, f);

        // Branco sobre preto: a intensidade vira o canal alfa
        RECT rc = { 0, 0, size, size };
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, &glyph, 1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
        GdiFlush();

        for (int i = 0; i < size * size; i++)
        {
            DWORD a = bits[i] & 0xFF;
            bits[i] = (a << 24) | ((GetRValue(color) * a / 255) << 16) | ((GetGValue(color) * a / 255) << 8) | (GetBValue(color) * a / 255);
        }

        SelectObject(dc, oldFont);
        SelectObject(dc, oldBitmap);
        DeleteObject(f);
        DeleteDC(dc);
        return bitmap;
    }

    int CALLBACK FoundFont(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM found)
    {
        *(bool*)found = true;
        return 0;
    }

    void CreateGlyphs()
    {
        bool fluent = false;
        LOGFONTW lf = {};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy_s(lf.lfFaceName, L"Segoe Fluent Icons");
        HDC dc = GetDC(nullptr);
        EnumFontFamiliesExW(dc, &lf, FoundFont, (LPARAM)&fluent, 0);
        ReleaseDC(nullptr, dc);

        const wchar_t* font = fluent ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
        const COLORREF green = RGB(46, 125, 30), blue = RGB(40, 90, 200), red = RGB(178, 34, 34);
        const struct { wchar_t c; COLORREF color; } defs[G_COUNT] = {
            { 0xE710, green }, { 0xE74D, red }, { 0xE894, red }, { 0xE7E8, red }, { 0xE768, green },
            { 0xE71A, red }, { 0xE8A7, blue }, { 0xE70E, blue }, { 0xE70F, blue }, { 0xE81C, blue } };

        for (int i = 0; i < G_COUNT; i++)
            g_glyphs[i] = CreateGlyph(defs[i].c, defs[i].color, Scale(16), font);
    }

    // ---------------------------------------------------------------- Lista e estado

    void Save()
    {
        std::vector<AppEntry> list(g_rows.begin(), g_rows.end());
        if (!SaveList(g_listFile, list))
            Ask(L"Falha ao salvar o arquivo XML", L"Aviso", MB_OK | MB_ICONWARNING);
    }

    // Monitorando ou com aplicativo aberto
    bool Active() { return g_monitoring || RunningCount() > 0; }

    void UpdateControls()
    {
        bool hasRows = !g_rows.empty();
        int running = RunningCount();
        bool canStart = hasRows && MarkedCount() > running;
        bool visible = AnyVisible();

        auto show = [](int id, bool on) { SendMessageW(g_toolbar, TB_HIDEBUTTON, id, MAKELPARAM(!on, 0)); };
        show(IDM_REMOVE, hasRows);
        show(IDM_PROPS, hasRows);
        show(1, hasRows);                    // separador adicionar/remover
        show(IDM_STARTALL, canStart);
        show(IDM_STOPALL, Active());
        show(2, Active());                   // separador iniciar/parar
        show(IDM_SHOWALL, running > 0 && !visible);
        show(IDM_HIDEALL, running > 0 && visible);
        show(3, running > 0);                // separador mostrar/ocultar
        show(IDM_DELALL, hasRows && !Active());

        std::wstring left = Active() ? L"MuStart em execução" : L"MuStart não está em execução";
        std::wstring right = running > 0 ? std::to_wstring(running) + L" aplicativos em execução."
                                         : L"Adicione ou clique em iniciar para executar.";
        right = L"\t\t" + right + L"    ";
        SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)left.c_str());
        SendMessageW(g_status, SB_SETTEXTW, 1, (LPARAM)right.c_str());

        if (ListView_GetItemCount(g_list) != (int)g_rows.size())
            ListView_SetItemCountEx(g_list, (int)g_rows.size(), LVSICF_NOSCROLL);
        InvalidateRect(g_list, nullptr, FALSE);
    }

    void SetColumnWidths()
    {
        RECT rc;
        GetClientRect(g_list, &rc);
        const int weights[COL_COUNT] = { 10, 42, 18, 18, 12 };
        int used = 0;
        for (int i = 0; i < COL_COUNT; i++)
        {
            int width = i == COL_COUNT - 1 ? rc.right - used : rc.right * weights[i] / 100;
            ListView_SetColumnWidth(g_list, i, width);
            used += width;
        }
    }

    RECT CellRect(int row, int col)
    {
        RECT rc = {};
        ListView_GetItemRect(g_list, row, &rc, LVIR_BOUNDS);
        int x = rc.left;
        for (int i = 0; i < col; i++) x += ListView_GetColumnWidth(g_list, i);
        rc.left = x;
        rc.right = x + ListView_GetColumnWidth(g_list, col);
        return rc;
    }

    // Ícone do executável (em cache por caminho)
    HICON AppIcon(const std::wstring& path)
    {
        static std::map<std::wstring, HICON> cache;
        auto found = cache.find(path);
        if (found != cache.end()) return found->second;

        SHFILEINFOW info = {};
        bool exists = FileExists(path);
        SHGetFileInfoW(exists ? path.c_str() : L"x.exe", FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
            SHGFI_ICON | SHGFI_SMALLICON | (exists ? 0 : SHGFI_USEFILEATTRIBUTES));
        if (exists) cache[path] = info.hIcon;
        else
        {
            static HICON generic = info.hIcon;
            if (info.hIcon != generic) DestroyIcon(info.hIcon);
            return generic;
        }
        return info.hIcon;
    }

    struct State { const wchar_t* text; COLORREF color; };

    State RowState(const Row& row)
    {
        if (row.process)
        {
            if (row.hung) return { L"Não responde", RGB(156, 101, 0) };
            if (row.awaitingWindow) return { L"Iniciando", RGB(40, 90, 200) };
            return { L"Rodando", RGB(46, 125, 30) };
        }
        if (row.failed) return { L"Falhou", RGB(178, 34, 34) };
        if (row.pendingRestart && row.run && g_monitoring) return { L"Reiniciando", RGB(156, 101, 0) };
        return { L"Parado", RGB(110, 110, 110) };
    }

    void DrawRow(HDC dc, int index)
    {
        if (index < 0 || index >= (int)g_rows.size()) return;
        const Row& row = g_rows[index];
        HGDIOBJ oldFont = SelectObject(dc, g_font);
        SetBkMode(dc, TRANSPARENT);

        // Temas do Windows (nulos se desativados, ex.: alto contraste: usa o desenho clássico)
        HTHEME listTheme = OpenThemeData(g_list, L"LISTVIEW");
        HTHEME buttonTheme = OpenThemeData(g_list, L"BUTTON");

        bool selected = index == g_selRow;
        RECT whole = CellRect(index, 0);
        whole.right = CellRect(index, COL_COUNT - 1).right;
        FillRect(dc, &whole, GetSysColorBrush(selected && !listTheme ? COLOR_HIGHLIGHT : COLOR_WINDOW));
        if (selected && listTheme) DrawThemeBackground(listTheme, dc, LVP_LISTITEM, LISS_SELECTED, &whole, nullptr);

        for (int col = 0; col < COL_COUNT; col++)
        {
            RECT rc = CellRect(index, col);
            RECT text = rc;
            InflateRect(&text, -Scale(6), 0);
            COLORREF color = GetSysColor(selected && !listTheme ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);
            std::wstring value;
            UINT align = DT_CENTER;

            switch (col)
            {
            case COL_RUN:
            {
                int size = Scale(13);
                RECT box = { (rc.left + rc.right - size) / 2, (rc.top + rc.bottom - size) / 2, 0, 0 };
                box.right = box.left + size;
                box.bottom = box.top + size;
                if (buttonTheme)
                {
                    // Enquanto o aplicativo roda, a marcação não pode ser alterada
                    int state = row.process ? (row.run ? CBS_CHECKEDDISABLED : CBS_UNCHECKEDDISABLED)
                                            : (row.run ? CBS_CHECKEDNORMAL : CBS_UNCHECKEDNORMAL);
                    DrawThemeBackground(buttonTheme, dc, BP_CHECKBOX, state, &box, nullptr);
                }
                else DrawFrameControl(dc, &box, DFC_BUTTON, DFCS_BUTTONCHECK | DFCS_FLAT | (row.run ? DFCS_CHECKED : 0));
                break;
            }
            case COL_NAME:
            {
                int size = Scale(16);
                DrawIconEx(dc, text.left, (rc.top + rc.bottom - size) / 2, AppIcon(row.path), size, size, 0, nullptr, DI_NORMAL);
                text.left += size + Scale(6);
                value = DisplayName(row);
                align = DT_LEFT;
                break;
            }
            case COL_STATUS:
            {
                State state = RowState(row);
                value = L"\x25CF  " + std::wstring(state.text);
                if (!(selected && !listTheme)) color = state.color;
                break;
            }
            case COL_UPTIME:
                value = row.process ? Duration(GetTickCount64() - row.startedAt) : L"-";
                break;
            case COL_RESTARTS:
                value = std::to_wstring(row.restarts);
                break;
            }

            if (!value.empty())
            {
                SetTextColor(dc, color);
                DrawTextW(dc, value.c_str(), -1, &text, align | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        }

        HPEN pen = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_3DLIGHT));
        HGDIOBJ oldPen = SelectObject(dc, pen);
        MoveToEx(dc, whole.left, whole.bottom - 1, nullptr);
        LineTo(dc, whole.right, whole.bottom - 1);
        SelectObject(dc, oldPen);
        DeleteObject(pen);

        if (listTheme) CloseThemeData(listTheme);
        if (buttonTheme) CloseThemeData(buttonTheme);
        SelectObject(dc, oldFont);
    }

    // Linha que indica onde o item arrastado vai cair
    void DrawDropMark(HDC dc)
    {
        if (!g_dragging || g_dropAt < 0 || g_rows.empty()) return;
        int last = (int)g_rows.size() - 1;
        RECT item = CellRect((std::min)(g_dropAt, last), 0);
        int y = g_dropAt > last ? item.bottom : item.top;
        RECT client;
        GetClientRect(g_list, &client);
        RECT mark = { 0, y - Scale(1), client.right, y + Scale(1) };
        FillRect(dc, &mark, GetSysColorBrush(COLOR_HIGHLIGHT));
    }

    // ---------------------------------------------------------------- Processos

    void Release(Row& row)
    {
        if (row.process) CloseHandle(row.process);
        row.process = nullptr;
        row.pid = 0;
        row.window = nullptr;
        row.awaitingWindow = false;
        row.hung = false;
    }

    void KillRow(Row& row)
    {
        row.pendingRestart = false;
        row.failed = false;
        if (row.process && WaitForSingleObject(row.process, 0) == WAIT_TIMEOUT)
        {
            std::wstring uptime = Duration(GetTickCount64() - row.startedAt);
            if (TerminateProcess(row.process, 1))
            {
                WaitForSingleObject(row.process, 2000);
                LogRow(LogLevel::Info, row, L"Parado pelo usuário (tempo no ar " + uptime + L")");
            }
            else
            {
                // Ex.: processo elevado. O MuStart deixa de acompanhá-lo
                LogRow(LogLevel::Error, row, L"Não foi possível encerrar: " + SystemMessage(GetLastError()));
            }
        }
        Release(row);
    }

    bool Exited(const Row& row) { return WaitForSingleObject(row.process, 0) != WAIT_TIMEOUT; }

    struct FindData { DWORD pid; HWND window; };

    BOOL CALLBACK FindMainWindow(HWND hwnd, LPARAM lParam)
    {
        FindData* data = (FindData*)lParam;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != data->pid || GetWindow(hwnd, GW_OWNER) || !IsWindowVisible(hwnd)) return TRUE;
        data->window = hwnd;
        return FALSE;
    }

    void ShowAppWindow(HWND window, bool show)
    {
        // ShowWindowAsync não trava o MuStart se o aplicativo estiver congelado
        ShowWindowAsync(window, !show ? SW_HIDE : IsIconic(window) ? SW_RESTORE : SW_SHOW);
    }

    void SetStepTimer() { SetTimer(g_main, TIMER_STEP, 50, nullptr); }

    // Registra a falha somente na primeira vez, para não repetir a cada verificação
    void StartFailed(Row& row, const std::wstring& reason)
    {
        if (!row.failed) LogRow(LogLevel::Error, row, L"Falha ao iniciar: " + reason);
        row.failed = true;
    }

    // Inicia o aplicativo de uma linha; devolve false se não foi possível
    bool StartRow(int id)
    {
        int i = FindRow(id);
        if (i < 0 || g_rows[i].process || g_rows[i].launching) return false;

        wchar_t full[32768];
        wchar_t* name = nullptr;
        DWORD length = GetFullPathNameW(g_rows[i].path.c_str(), 32768, full, &name);
        if (length == 0 || length >= 32768 || !name || !FileExists(full))
        {
            StartFailed(g_rows[i], L"arquivo não encontrado: " + g_rows[i].path);
            return false;
        }

        std::wstring file = full;
        std::wstring directory(full, name - full);
        std::wstring params = g_rows[i].params;
        g_rows[i].launching = true;

        SHELLEXECUTEINFOW info = { sizeof(info) };
        info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        info.hwnd = g_main;
        info.lpFile = file.c_str();
        info.lpParameters = params.c_str();
        info.lpDirectory = directory.c_str();
        info.nShow = SW_SHOWNORMAL;

        // Pode processar mensagens (ex.: UAC): não guardar referências à linha
        bool wasBusy = g_busy;
        g_busy = true;
        BOOL ok = ShellExecuteExW(&info);
        DWORD error = GetLastError();
        g_busy = wasBusy;

        i = FindRow(id);
        if (i >= 0) g_rows[i].launching = false;
        if (i < 0)
        {
            if (ok && info.hProcess) CloseHandle(info.hProcess);
            return false;
        }
        if (!ok || !info.hProcess)
        {
            StartFailed(g_rows[i], ok ? std::wstring(L"o Windows não devolveu o processo") : SystemMessage(error));
            UpdateControls();
            return false;
        }

        Row& row = g_rows[i];
        row.process = info.hProcess;
        row.pid = GetProcessId(info.hProcess);
        row.window = nullptr;
        row.awaitingWindow = true;
        row.startedAt = GetTickCount64();
        row.idleAt = 0;
        row.failed = false;

        std::wstring pid = L" (PID " + std::to_wstring(row.pid) + L")";
        if (row.pendingRestart)
        {
            row.pendingRestart = false;
            row.restarts++;
            LogRow(LogLevel::Warning, row, L"Reiniciado automaticamente" + pid);
        }
        else LogRow(LogLevel::Info, row, L"Iniciado" + pid);

        SetStepTimer();
        UpdateControls();
        return true;
    }

    // O processo terminou sem que o usuário pedisse
    void HandleExit(Row& row)
    {
        DWORD code = 0;
        GetExitCodeProcess(row.process, &code);
        ULONGLONG uptime = GetTickCount64() - row.startedAt;
        Release(row);

        wchar_t hex[16];
        swprintf_s(hex, L"0x%08lX", code);
        std::wstring up = L" (tempo no ar " + Duration(uptime) + L")";

        if (code >= 0xC0000000 && code < 0xD0000000)
        {
            const wchar_t* cause = code == 0xC0000005 ? L"violação de acesso"
                                 : code == 0xC00000FD ? L"estouro de pilha"
                                 : code == 0xC0000409 ? L"corrupção de memória ou abort"
                                 : code == 0xC0000135 ? L"DLL não encontrada"
                                 : code == 0xC000013A ? L"console fechado" : L"exceção não tratada";
            LogRow(LogLevel::Error, row, std::wstring(L"Crash: ") + cause + L", código " + hex + up);
        }
        else if (code != 0) LogRow(LogLevel::Error, row, L"Encerrado com erro, código " + std::to_wstring(code) + up);
        else LogRow(LogLevel::Warning, row, L"Encerrado, código 0" + up);

        row.failed = code != 0;
        row.pendingRestart = true;

        // Detecção de travamento em laço: 5 execuções seguidas menores que 10 segundos
        row.fastExits = uptime < 10000 ? row.fastExits + 1 : 0;
        if (g_monitoring && row.run && row.fastExits >= 5)
        {
            row.fastExits = 0;
            row.run = false;
            row.failed = true;
            row.pendingRestart = false;
            LogRow(LogLevel::Error, row, L"Reinício automático desativado: fechou 5 vezes seguidas logo após iniciar");
            std::wstring* text = new std::wstring(DisplayName(row) +
                L" fecha logo após iniciar. A reinicialização automática foi desativada para ele.");
            PostMessageW(g_main, WM_APP_CRASH, 0, (LPARAM)text);
            Save();
        }
    }

    // A cada segundo: saídas, travamentos e tempo no ar
    void EverySecond()
    {
        if (g_busy) return;
        bool changed = false, running = false;

        for (Row& row : g_rows)
        {
            if (!row.process) continue;
            if (Exited(row))
            {
                HandleExit(row);
                changed = true;
                continue;
            }
            running = true;

            bool hung = row.window && IsHungAppWindow(row.window);
            if (hung != row.hung)
            {
                row.hung = hung;
                LogRow(hung ? LogLevel::Warning : LogLevel::Info, row, hung ? L"Não está respondendo" : L"Voltou a responder");
            }
        }

        if (changed) UpdateControls();
        else if (running) InvalidateRect(g_list, nullptr, FALSE);
    }

    // Espera a janela principal aparecer e aplica o modo de janela configurado
    void PollWindows()
    {
        ULONGLONG now = GetTickCount64();
        bool changed = false;

        for (Row& row : g_rows)
        {
            if (!row.awaitingWindow) continue;

            if (Exited(row))
            {
                // A saída é tratada em EverySecond
                row.awaitingWindow = false;
                continue;
            }

            if (!row.idleAt)
            {
                DWORD idle = WaitForInputIdle(row.process, 0);
                if (idle == WAIT_TIMEOUT && now - row.startedAt < (ULONGLONG)g_settings.startDelay) continue;
                row.idleAt = now;
            }

            FindData data = { row.pid, nullptr };
            EnumWindows(FindMainWindow, (LPARAM)&data);

            if (data.window)
            {
                row.window = data.window;
                row.awaitingWindow = false;
                if (g_settings.mode == WindowMode::Hide) ShowAppWindow(data.window, false);
                else if (g_settings.mode == WindowMode::Minimize) ShowWindowAsync(data.window, SW_MINIMIZE);
                changed = true;
            }
            else if (now - row.idleAt > 2500)
            {
                row.awaitingWindow = false;
                changed = true;
            }
        }

        if (changed) UpdateControls();
    }

    // Verifica uma linha marcada para executar; devolve true se iniciou um processo
    bool CheckRow(int id)
    {
        int i = FindRow(id);
        if (i < 0 || !g_rows[i].run) return false;

        if (g_rows[i].process)
        {
            if (!Exited(g_rows[i])) return false;
            HandleExit(g_rows[i]);
            if (!g_rows[i].run) return false;    // desativado por fechar em laço
        }
        return StartRow(id);
    }

    void StopMonitoring()
    {
        if (g_monitoring) LogMain(L"Monitoramento parado");
        g_monitoring = false;
        g_queue.clear();
        g_spacingId = 0;
        KillTimer(g_main, TIMER_CHECK);
    }

    // Avança a fila respeitando o atraso entre um aplicativo e o próximo
    void Step()
    {
        if (g_busy) return;
        PollWindows();

        if (g_spacingId)
        {
            int i = FindRow(g_spacingId);
            if (i >= 0 && g_rows[i].process &&
                (g_rows[i].awaitingWindow || GetTickCount64() - g_spacingStart < (ULONGLONG)g_settings.startDelay))
                return;
            g_spacingId = 0;
        }

        while (g_monitoring && !g_queue.empty())
        {
            int id = g_queue.front();
            g_queue.erase(g_queue.begin());
            if (CheckRow(id))
            {
                g_spacingId = id;
                g_spacingStart = GetTickCount64();
                return;
            }
        }

        UpdateControls();
        if (std::none_of(g_rows.begin(), g_rows.end(), [](const Row& r) { return r.awaitingWindow; }))
            KillTimer(g_main, TIMER_STEP);
    }

    void BeginCheck()
    {
        if (!g_queue.empty() || g_spacingId || g_busy) return;
        for (const Row& r : g_rows) g_queue.push_back(r.id);
        SetStepTimer();
        Step();
    }

    void StartMonitoring()
    {
        if (!g_monitoring) LogMain(L"Monitoramento iniciado");
        g_monitoring = true;
        SetTimer(g_main, TIMER_CHECK, g_settings.checkInterval, nullptr);
    }

    // ---------------------------------------------------------------- Bandeja

    NOTIFYICONDATAW TrayData()
    {
        NOTIFYICONDATAW n = { sizeof(n) };
        n.hWnd = g_main;
        n.uID = 1;
        return n;
    }

    void AddTray()
    {
        NOTIFYICONDATAW n = TrayData();
        n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        n.uCallbackMessage = WM_APP_TRAY;
        n.hIcon = g_icon;
        wcscpy_s(n.szTip, AppName);
        g_tray = Shell_NotifyIconW(NIM_ADD, &n) != 0;
    }

    void Balloon(const wchar_t* title, const wchar_t* text)
    {
        if (!g_tray) return;
        NOTIFYICONDATAW n = TrayData();
        n.uFlags = NIF_INFO;
        n.dwInfoFlags = NIIF_INFO;
        wcscpy_s(n.szInfoTitle, title);
        wcscpy_s(n.szInfo, text);
        Shell_NotifyIconW(NIM_MODIFY, &n);
    }

    void Restore()
    {
        if (g_tray)
        {
            NOTIFYICONDATAW n = TrayData();
            Shell_NotifyIconW(NIM_DELETE, &n);
            g_tray = false;
        }
        ShowWindow(g_main, SW_SHOW);
        ShowWindow(g_main, SW_RESTORE);
        SetForegroundWindow(g_main);
        UpdateControls();
    }

    // ---------------------------------------------------------------- Seleção e ordem

    void Select(int row)
    {
        g_selRow = row;
        if (row >= 0) ListView_EnsureVisible(g_list, row, FALSE);
        InvalidateRect(g_list, nullptr, FALSE);
    }

    // Move a linha "from" para a posição de inserção "to" (0..n)
    void MoveRow(int from, int to)
    {
        int count = (int)g_rows.size();
        if (from < 0 || from >= count || to < 0 || to > count || to == from || to == from + 1) return;

        Row row = g_rows[from];
        g_rows.erase(g_rows.begin() + from);
        if (to > from) to--;
        g_rows.insert(g_rows.begin() + to, row);
        LogRow(LogLevel::Info, row, L"Ordem alterada: posição " + std::to_wstring(from + 1) + L" para " + std::to_wstring(to + 1));
        Save();
        Select(to);
        UpdateControls();
    }

    // ---------------------------------------------------------------- Comandos

    bool BrowseExecutable(HWND owner, std::wstring& result)
    {
        static wchar_t buffer[32768];
        buffer[0] = 0;
        OPENFILENAMEW ofn = { sizeof(ofn) };
        ofn.hwndOwner = owner;
        ofn.lpstrFilter = L"Arquivos Executáveis (*.exe)\0*.exe\0";
        ofn.lpstrFile = buffer;
        ofn.nMaxFile = 32768;
        ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&ofn)) return false;
        result = buffer;
        return true;
    }

    void ToggleRun(int index)
    {
        if (index < 0 || index >= (int)g_rows.size() || g_rows[index].process) return;
        Row& row = g_rows[index];
        row.run = !row.run;
        row.fastExits = 0;
        row.failed = false;
        row.pendingRestart = false;
        LogRow(LogLevel::Info, row, row.run ? L"Marcado para executar" : L"Desmarcado");
        Save();
        UpdateControls();
    }

    void AddPath(const std::wstring& path)
    {
        Row row;
        row.id = g_nextId++;
        row.path = path;
        g_rows.push_back(row);
        LogRow(LogLevel::Info, row, L"Aplicativo adicionado: " + path);
        Save();
        UpdateControls();
        Select((int)g_rows.size() - 1);
    }

    // Executáveis arrastados para a janela
    void DropFiles(HDROP drop)
    {
        UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> accepted;
        for (UINT i = 0; i < count; i++)
        {
            wchar_t path[32768];
            if (!DragQueryFileW(drop, i, path, 32768)) continue;
            std::wstring file = path;
            if (file.size() > 4 && _wcsicmp(file.c_str() + file.size() - 4, L".exe") == 0 && FileExists(file))
                accepted.push_back(file);
        }
        DragFinish(drop);

        for (const std::wstring& file : accepted) AddPath(file);
        if (accepted.empty()) Error(L"Arraste somente arquivos executáveis (.exe)");
    }

    struct Properties { AppEntry entry; bool running; };

    INT_PTR CALLBACK PropsProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        static Properties* props;
        auto text = [dlg](int id) {
            std::wstring value(GetWindowTextLengthW(GetDlgItem(dlg, id)) + 1, L'\0');
            value.resize(GetDlgItemTextW(dlg, id, &value[0], (int)value.size()));
            return value;
        };

        switch (msg)
        {
        case WM_INITDIALOG:
            props = (Properties*)lParam;
            SetDlgItemTextW(dlg, IDC_NAME, props->entry.name.c_str());
            SendDlgItemMessageW(dlg, IDC_NAME, EM_SETCUEBANNER, TRUE, (LPARAM)FileName(props->entry.path).c_str());
            SetDlgItemTextW(dlg, IDC_PATH, props->entry.path.c_str());
            SetDlgItemTextW(dlg, IDC_PARAMS, props->entry.params.c_str());
            if (props->running)
            {
                SendDlgItemMessageW(dlg, IDC_PATH, EM_SETREADONLY, TRUE, 0);
                SendDlgItemMessageW(dlg, IDC_PARAMS, EM_SETREADONLY, TRUE, 0);
                EnableWindow(GetDlgItem(dlg, IDC_BROWSE), FALSE);
                SetDlgItemTextW(dlg, IDC_NOTE, L"Pare o aplicativo para alterar o caminho ou os parâmetros.");
            }
            return TRUE;

        case WM_COMMAND:
            if (LOWORD(wParam) == IDC_BROWSE)
            {
                std::wstring path;
                if (BrowseExecutable(dlg, path)) SetDlgItemTextW(dlg, IDC_PATH, path.c_str());
                return TRUE;
            }
            if (LOWORD(wParam) == IDOK)
            {
                std::wstring path = text(IDC_PATH);
                if (path != props->entry.path && !FileExists(path))
                {
                    MessageBoxW(dlg, L"Informe um caminho válido", L"Erro", MB_OK | MB_ICONERROR);
                    return TRUE;
                }
                props->entry.name = text(IDC_NAME);
                props->entry.path = path;
                props->entry.params = text(IDC_PARAMS);
                EndDialog(dlg, IDOK);
                return TRUE;
            }
            if (LOWORD(wParam) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
            break;
        }
        return FALSE;
    }

    void CmdProperties()
    {
        if (g_selRow < 0 || g_selRow >= (int)g_rows.size()) return;
        int id = g_rows[g_selRow].id;
        Properties props = { g_rows[g_selRow], g_rows[g_selRow].process != nullptr };
        if (DialogBoxParamW(g_instance, MAKEINTRESOURCEW(IDD_PROPS), g_main, PropsProc, (LPARAM)&props) != IDOK) return;

        // A verificação continua rodando durante o diálogo
        int i = FindRow(id);
        if (i < 0) return;
        Row& row = g_rows[i];
        bool changed = row.name != props.entry.name;
        row.name = props.entry.name;
        if (!row.process && (row.path != props.entry.path || row.params != props.entry.params))
        {
            row.path = props.entry.path;
            row.params = props.entry.params;
            row.failed = false;
            row.fastExits = 0;
            changed = true;
        }
        if (!changed) return;
        LogRow(LogLevel::Info, row, L"Propriedades alteradas");
        Save();
        UpdateControls();
    }

    void CmdOpenFolder()
    {
        if (g_selRow < 0 || g_selRow >= (int)g_rows.size()) return;
        std::wstring args = L"/select,\"" + g_rows[g_selRow].path + L"\"";
        ShellExecuteW(g_main, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    }

    void CmdAdd()
    {
        std::wstring path;
        if (BrowseExecutable(g_main, path)) AddPath(path);
    }

    void CmdRemove()
    {
        if (g_selRow < 0 || g_selRow >= (int)g_rows.size()) return;
        int id = g_rows[g_selRow].id;
        const wchar_t* stopFirst = L"Pare o aplicativo selecionado antes de removê-lo";

        if (g_rows[g_selRow].process) { Error(stopFirst); return; }
        if (Ask(L"Remover o aplicativo selecionado?", L"Pergunta", MB_YESNO | MB_ICONQUESTION) != IDYES) return;

        // A verificação continua rodando durante a pergunta
        int i = FindRow(id);
        if (i < 0) return;
        if (g_rows[i].process) { Error(stopFirst); return; }

        LogRow(LogLevel::Info, g_rows[i], L"Aplicativo removido");
        g_rows.erase(g_rows.begin() + i);
        g_selRow = (std::min)(i, (int)g_rows.size() - 1);
        Save();
        UpdateControls();
    }

    void CmdDeleteAll()
    {
        const wchar_t* busy = L"Falha ao remover os aplicativos, verifique se o MuStart não está em execução.";
        if (Active()) { Error(busy); return; }
        if (Ask(L"Remover todos os aplicativos do MuStart?", L"Pergunta", MB_YESNO) != IDYES) return;
        if (Active()) { Error(busy); return; }

        g_rows.clear();
        g_selRow = -1;
        LogMain(L"Todos os aplicativos foram removidos");
        Save();
        UpdateControls();
    }

    void CmdStartAll()
    {
        Balloon(L"Informação", L"MuStart está iniciando todos os aplicativos, aguarde.");
        LogMain(L"Iniciar Todos");
        for (Row& r : g_rows)
        {
            r.fastExits = 0;
            if (!r.process) { r.restarts = 0; r.failed = false; r.pendingRestart = false; }
        }
        StartMonitoring();
        BeginCheck();
        UpdateControls();
    }

    void CmdStopAll()
    {
        Balloon(L"Informação", L"MuStart está parando todos os aplicativos, aguarde.");
        LogMain(L"Parar Todos");
        StopMonitoring();
        for (Row& r : g_rows) KillRow(r);
        UpdateControls();
    }

    void CmdShowHideAll(bool show)
    {
        Balloon(L"Informação", show ? L"MuStart está exibindo todos os aplicativos, aguarde."
                                    : L"MuStart está ocultando todos os aplicativos, aguarde.");
        LogMain(show ? L"Mostrar Todos" : L"Ocultar Todos");
        for (Row& r : g_rows)
            if (r.process && r.window && !Exited(r)) ShowAppWindow(r.window, show);
        SetTimer(g_main, TIMER_STEP, 100, nullptr);   // atualiza os botões depois que as janelas reagirem
    }

    void CmdStart()
    {
        if (g_selRow < 0 || g_selRow >= (int)g_rows.size() || g_rows[g_selRow].process) return;
        int id = g_rows[g_selRow].id;

        // Iniciar manualmente marca para executar (passa a ser monitorado)
        g_rows[g_selRow].run = true;
        g_rows[g_selRow].fastExits = 0;
        g_rows[g_selRow].restarts = 0;
        g_rows[g_selRow].failed = false;
        g_rows[g_selRow].pendingRestart = false;
        Save();
        StartRow(id);

        if (RunningCount() >= MarkedCount()) StartMonitoring();
        UpdateControls();
    }

    void CmdStop()
    {
        if (g_selRow < 0 || g_selRow >= (int)g_rows.size() || !g_rows[g_selRow].process) return;
        Row& row = g_rows[g_selRow];
        KillRow(row);
        row.run = false;                     // senão a verificação o reiniciaria
        Save();
        // Mantém o monitoramento se outro aplicativo aguarda reinício
        if (RunningCount() == 0 && std::none_of(g_rows.begin(), g_rows.end(),
                [](const Row& r) { return r.run && r.pendingRestart; }))
            StopMonitoring();
        UpdateControls();
    }

    void CmdShowHide(bool show)
    {
        if (g_selRow < 0 || g_selRow >= (int)g_rows.size()) return;
        Row& row = g_rows[g_selRow];
        if (row.process && row.window && !Exited(row))
        {
            ShowAppWindow(row.window, show);
            LogRow(LogLevel::Info, row, show ? L"Janela exibida" : L"Janela ocultada");
        }
        SetTimer(g_main, TIMER_STEP, 100, nullptr);
    }

    INT_PTR CALLBACK SettingsProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_INITDIALOG:
        {
            SendDlgItemMessageW(dlg, IDC_CHECK_SPIN, UDM_SETRANGE32, 1, 3600);
            SendDlgItemMessageW(dlg, IDC_CHECK_SPIN, UDM_SETPOS32, 0, g_settings.checkInterval / 1000);
            SendDlgItemMessageW(dlg, IDC_DELAY_SPIN, UDM_SETRANGE32, 0, 600000);
            SendDlgItemMessageW(dlg, IDC_DELAY_SPIN, UDM_SETPOS32, 0, g_settings.startDelay);
            UDACCEL accel = { 0, 500 };
            SendDlgItemMessageW(dlg, IDC_DELAY_SPIN, UDM_SETACCEL, 1, (LPARAM)&accel);
            for (const wchar_t* item : { L"Mostrar", L"Ocultar", L"Minimizar" })
                SendDlgItemMessageW(dlg, IDC_MODE, CB_ADDSTRING, 0, (LPARAM)item);
            SendDlgItemMessageW(dlg, IDC_MODE, CB_SETCURSEL, (WPARAM)g_settings.mode, 0);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == IDOK)
            {
                int seconds = (int)GetDlgItemInt(dlg, IDC_CHECK_EDIT, nullptr, FALSE);
                int delay = (int)GetDlgItemInt(dlg, IDC_DELAY_EDIT, nullptr, FALSE);
                int mode = (int)SendDlgItemMessageW(dlg, IDC_MODE, CB_GETCURSEL, 0, 0);
                g_settings.checkInterval = (std::max)(1, (std::min)(3600, seconds)) * 1000;
                g_settings.startDelay = (std::max)(0, (std::min)(600000, delay));
                g_settings.mode = (WindowMode)(std::max)(0, mode);
                EndDialog(dlg, IDOK);
                return TRUE;
            }
            if (LOWORD(wParam) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
            break;
        }
        (void)lParam;
        return FALSE;
    }

    void CmdSettings()
    {
        if (DialogBoxParamW(g_instance, MAKEINTRESOURCEW(IDD_SETTINGS), g_main, SettingsProc, 0) != IDOK) return;
        if (!SaveSettings(g_settings)) Ask(L"Falha ao salvar as configurações", L"Aviso", MB_OK | MB_ICONWARNING);
        LogMain(L"Configurações alteradas: verificação " + std::to_wstring(g_settings.checkInterval / 1000) +
            L" s, atraso " + std::to_wstring(g_settings.startDelay) + L" ms");
        if (g_monitoring) StartMonitoring();
    }

    // ---------------------------------------------------------------- Menus

    void AddItem(HMENU menu, UINT id, const wchar_t* text, HBITMAP bitmap)
    {
        MENUITEMINFOW item = { sizeof(item) };
        item.fMask = MIIM_ID | MIIM_STRING | MIIM_BITMAP;
        item.wID = id;
        item.dwTypeData = const_cast<wchar_t*>(text);
        item.hbmpItem = bitmap;
        InsertMenuItemW(menu, GetMenuItemCount(menu), TRUE, &item);
    }

    void AddSeparator(HMENU menu) { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); }

    // Os menus são remontados a cada abertura, conforme o estado atual
    void FillMenu(HMENU menu, int kind)
    {
        while (GetMenuItemCount(menu) > 0) DeleteMenu(menu, 0, MF_BYPOSITION);

        bool hasRows = !g_rows.empty();
        int running = RunningCount();
        bool canStart = hasRows && MarkedCount() > running;
        bool visible = AnyVisible();

        if (kind == 0)          // Arquivo
        {
            AddItem(menu, IDM_EXIT, L"Sair", g_glyphs[G_EXIT]);
        }
        else if (kind == 1)     // Aplicativos
        {
            AddItem(menu, IDM_ADD, L"Adicionar", g_glyphs[G_ADD]);
            if (hasRows)
            {
                AddItem(menu, IDM_PROPS, L"Propriedades...\tAlt+Enter", g_glyphs[G_PROPS]);
                AddItem(menu, IDM_REMOVE, L"Remover\tDel", g_glyphs[G_DELETE]);
                AddSeparator(menu);
            }
            if (canStart) AddItem(menu, IDM_STARTALL, L"Iniciar Todos", g_glyphs[G_START]);
            if (Active())
            {
                AddItem(menu, IDM_STOPALL, L"Parar Todos", g_glyphs[G_STOP]);
                if (running > 0)
                {
                    AddSeparator(menu);
                    if (visible) AddItem(menu, IDM_HIDEALL, L"Ocultar Todos", g_glyphs[G_HIDE]);
                    else AddItem(menu, IDM_SHOWALL, L"Mostrar Todos", g_glyphs[G_SHOW]);
                }
            }
            else if (hasRows)
            {
                AddSeparator(menu);
                AddItem(menu, IDM_DELALL, L"Excluir Todos", g_glyphs[G_DELALL]);
            }
        }
        else                    // Bandeja
        {
            AddItem(menu, IDM_OPEN, L"Abrir MuStart", g_glyphs[G_SHOW]);
            AddSeparator(menu);
            if (canStart) AddItem(menu, IDM_STARTALL, L"Iniciar Todos", g_glyphs[G_START]);
            if (Active()) AddItem(menu, IDM_STOPALL, L"Parar Todos", g_glyphs[G_STOP]);
            if (running > 0)
            {
                AddSeparator(menu);
                if (visible) AddItem(menu, IDM_HIDEALL, L"Ocultar Todos", g_glyphs[G_HIDE]);
                else AddItem(menu, IDM_SHOWALL, L"Mostrar Todos", g_glyphs[G_SHOW]);
            }
            AddSeparator(menu);
            AddItem(menu, IDM_LOGS, L"Logs", g_glyphs[G_LOGS]);
            AddItem(menu, IDM_EXIT, L"Sair do MuStart", g_glyphs[G_EXIT]);
        }
    }

    HMENU g_fileMenu, g_appsMenu;

    HMENU CreateMainMenu()
    {
        HMENU bar = CreateMenu();
        g_fileMenu = CreatePopupMenu();
        g_appsMenu = CreatePopupMenu();
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)g_fileMenu, L"&Arquivo");
        AppendMenuW(bar, MF_POPUP, (UINT_PTR)g_appsMenu, L"A&plicativos");
        AppendMenuW(bar, MF_STRING, IDM_LOGS, L"&Logs");
        AppendMenuW(bar, MF_STRING, IDM_SETTINGS, L"&Configurações");
        return bar;
    }

    void TrackMenu(HMENU menu, POINT pt)
    {
        SetForegroundWindow(g_main);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_main, nullptr);
        PostMessageW(g_main, WM_NULL, 0, 0);
    }

    void ShowTrayMenu()
    {
        HMENU menu = CreatePopupMenu();
        FillMenu(menu, 2);
        POINT pt;
        GetCursorPos(&pt);
        TrackMenu(menu, pt);
        DestroyMenu(menu);
    }

    void ShowGridMenu(int row, POINT pt)
    {
        HMENU menu = CreatePopupMenu();
        AddItem(menu, IDM_ADD, L"Adicionar Aplicativo", g_glyphs[G_ADD]);
        if (row >= 0)
        {
            bool running = g_rows[row].process != nullptr;
            if (!running) AddItem(menu, IDM_REMOVE, L"Excluir Aplicativo", g_glyphs[G_DELETE]);
            AddSeparator(menu);
            if (!running) AddItem(menu, IDM_START, L"Iniciar Aplicativo", g_glyphs[G_START]);
            else
            {
                AddItem(menu, IDM_STOP, L"Parar Aplicativo", g_glyphs[G_STOP]);
                AddSeparator(menu);
                AddItem(menu, IDM_SHOW, L"Mostrar Aplicativo", g_glyphs[G_SHOW]);
                AddItem(menu, IDM_HIDE, L"Ocultar Aplicativo", g_glyphs[G_HIDE]);
            }
            AddSeparator(menu);
            if (row > 0) AppendMenuW(menu, MF_STRING, IDM_UP, L"Mover para cima\tCtrl+Seta");
            if (row < (int)g_rows.size() - 1) AppendMenuW(menu, MF_STRING, IDM_DOWN, L"Mover para baixo\tCtrl+Seta");
            AppendMenuW(menu, MF_STRING, IDM_FOLDER, L"Abrir pasta");
            AddItem(menu, IDM_PROPS, L"Propriedades...", g_glyphs[G_PROPS]);
        }
        TrackMenu(menu, pt);
        DestroyMenu(menu);
    }

    // ---------------------------------------------------------------- Lista

    bool HitTest(LPARAM lParam, int& row, int& col)
    {
        LVHITTESTINFO hit = {};
        hit.pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ListView_SubItemHitTest(g_list, &hit);
        row = hit.iItem;
        col = hit.iSubItem;
        return row >= 0 && row < (int)g_rows.size();
    }

    void DoubleClick(int row, int col)
    {
        if (col == COL_RUN) ToggleRun(row);
        else if (g_rows[row].process)
        {
            HWND window = g_rows[row].window;
            if (window) CmdShowHide(!IsWindowVisible(window));
        }
        else CmdProperties();
    }

    void EndDrag()
    {
        g_pressRow = -1;
        if (!g_dragging) return;
        g_dragging = false;
        g_dropAt = -1;
        InvalidateRect(g_list, nullptr, FALSE);
    }

    void Drag(HWND hwnd, LPARAM lParam)
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (!g_dragging)
        {
            if (abs(pt.x - g_pressPoint.x) < GetSystemMetrics(SM_CXDRAG) && abs(pt.y - g_pressPoint.y) < GetSystemMetrics(SM_CYDRAG)) return;
            g_dragging = true;
            SendMessageW(g_tip, TTM_POP, 0, 0);
        }

        // Insere antes ou depois da linha conforme a metade sob o cursor
        int count = (int)g_rows.size();
        int at = count;
        for (int i = ListView_GetTopIndex(hwnd); i < count; i++)
        {
            RECT rc = CellRect(i, 0);
            if (pt.y < (rc.top + rc.bottom) / 2) { at = i; break; }
        }
        g_dropAt = at;

        // Rola a lista ao arrastar até as bordas
        RECT header, client;
        GetWindowRect(ListView_GetHeader(hwnd), &header);
        GetClientRect(hwnd, &client);
        if (pt.y < header.bottom - header.top && at > 0) ListView_EnsureVisible(hwnd, at - 1, FALSE);
        else if (pt.y > client.bottom && at < count) ListView_EnsureVisible(hwnd, at, FALSE);

        SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    // Dica com caminho e parâmetros da linha sob o cursor
    void TrackTip(HWND hwnd, LPARAM lParam)
    {
        int row, col;
        if (!HitTest(lParam, row, col)) row = -1;
        if (row == g_tipRow) return;
        g_tipRow = row;
        SendMessageW(g_tip, TTM_POP, 0, 0);

        TTTOOLINFOW tool = { sizeof(tool) };
        tool.hwnd = hwnd;
        tool.uId = 1;
        if (row >= 0) ListView_GetItemRect(hwnd, row, &tool.rect, LVIR_BOUNDS);
        SendMessageW(g_tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&tool);
    }

    LRESULT CALLBACK ListProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
    {
        int row, col;
        switch (msg)
        {
        case WM_LBUTTONDOWN:
        {
            SetFocus(hwnd);
            if (!HitTest(lParam, row, col)) return 0;
            Select(row);
            if (col == COL_RUN) ToggleRun(row);
            else
            {
                g_pressRow = row;
                g_pressPoint = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_pressRow >= 0 && GetCapture() == hwnd) Drag(hwnd, lParam);
            else TrackTip(hwnd, lParam);
            break;
        case WM_LBUTTONUP:
            if (g_pressRow >= 0)
            {
                int from = g_pressRow, to = g_dragging ? g_dropAt : -1;
                EndDrag();
                ReleaseCapture();
                if (to >= 0) MoveRow(from, to);
                return 0;
            }
            break;
        case WM_CAPTURECHANGED:
            EndDrag();
            break;
        case WM_LBUTTONDBLCLK:
            if (HitTest(lParam, row, col))
            {
                Select(row);
                DoubleClick(row, col);
            }
            return 0;
        case WM_RBUTTONDOWN:
            SetFocus(hwnd);
            if (HitTest(lParam, row, col)) Select(row);
            return 0;
        case WM_RBUTTONUP:
        {
            bool onRow = HitTest(lParam, row, col);
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);
            ShowGridMenu(onRow ? row : -1, pt);
            return 0;
        }
        case WM_SYSKEYDOWN:
            if (wParam == VK_RETURN) { CmdProperties(); return 0; }
            break;
        case WM_KEYDOWN:
        {
            if (wParam == VK_ESCAPE && g_dragging) { EndDrag(); ReleaseCapture(); return 0; }
            int last = (int)g_rows.size() - 1;
            if (last < 0) break;
            int r = (std::max)(g_selRow, 0);
            bool ctrl = GetKeyState(VK_CONTROL) < 0;
            if (wParam == VK_UP && ctrl) MoveRow(g_selRow, g_selRow - 1);
            else if (wParam == VK_DOWN && ctrl) MoveRow(g_selRow, g_selRow + 2);
            else if (wParam == VK_UP) Select((std::max)(r - 1, 0));
            else if (wParam == VK_DOWN) Select((std::min)(r + 1, last));
            else if (wParam == VK_HOME) Select(0);
            else if (wParam == VK_END) Select(last);
            else if (wParam == VK_SPACE) ToggleRun(g_selRow);
            else if (wParam == VK_DELETE) CmdRemove();
            else if (wParam == VK_RETURN) CmdProperties();
            else break;
            return 0;
        }
        case WM_CHAR:
            return 0;                        // sem busca incremental do ListView
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    // ---------------------------------------------------------------- Janela principal

    void CreateControls(HWND hwnd)
    {
        g_toolbar = CreateWindowExW(0, TOOLBARCLASSNAMEW, nullptr, WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | TBSTYLE_TOOLTIPS,
            0, 0, 0, 0, hwnd, nullptr, g_instance, nullptr);
        SendMessageW(g_toolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);

        HIMAGELIST images = ImageList_Create(Scale(16), Scale(16), ILC_COLOR32, G_COUNT, 0);
        for (int i = 0; i < G_COUNT; i++) ImageList_Add(images, g_glyphs[i], nullptr);
        SendMessageW(g_toolbar, TB_SETIMAGELIST, 0, (LPARAM)images);

        auto button = [](int image, int id) {
            TBBUTTON b = {};
            b.iBitmap = image; b.idCommand = id; b.fsState = TBSTATE_ENABLED; b.fsStyle = BTNS_BUTTON;
            return b;
        };
        auto separator = [](int id) {
            TBBUTTON b = {};
            b.idCommand = id; b.fsStyle = BTNS_SEP;
            return b;
        };
        TBBUTTON buttons[] = {
            button(G_ADD, IDM_ADD), button(G_PROPS, IDM_PROPS), button(G_DELETE, IDM_REMOVE), separator(1),
            button(G_START, IDM_STARTALL), button(G_STOP, IDM_STOPALL), separator(2),
            button(G_SHOW, IDM_SHOWALL), button(G_HIDE, IDM_HIDEALL), separator(3),
            button(G_DELALL, IDM_DELALL), separator(4), button(G_LOGS, IDM_LOGS) };
        SendMessageW(g_toolbar, TB_ADDBUTTONSW, _countof(buttons), (LPARAM)buttons);

        g_list = CreateWindowExW(0, WC_LISTVIEWW, nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_NOSORTHEADER | LVS_SINGLESEL,
            0, 0, 0, 0, hwnd, nullptr, g_instance, nullptr);
        SetWindowTheme(g_list, L"Explorer", nullptr);
        ListView_SetExtendedListViewStyle(g_list, LVS_EX_DOUBLEBUFFER | LVS_EX_FULLROWSELECT);
        ListView_SetImageList(g_list, ImageList_Create(1, Scale(26), ILC_COLOR32, 1, 0), LVSIL_SMALL);

        const wchar_t* titles[COL_COUNT] = { L"Executar", L"Aplicativo", L"Status", L"Tempo no ar", L"Reinícios" };
        for (int i = 0; i < COL_COUNT; i++)
        {
            LVCOLUMNW column = {};
            column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
            column.fmt = LVCFMT_CENTER;
            column.cx = 50;
            column.pszText = const_cast<wchar_t*>(titles[i]);
            ListView_InsertColumn(g_list, i, &column);
        }
        SetWindowSubclass(g_list, ListProc, 1, 0);

        g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
            0, 0, 0, 0, hwnd, nullptr, g_instance, nullptr);
        TTTOOLINFOW tool = { sizeof(tool) };
        tool.uFlags = TTF_SUBCLASS;
        tool.hwnd = g_list;
        tool.uId = 1;
        tool.lpszText = LPSTR_TEXTCALLBACKW;
        SendMessageW(g_tip, TTM_ADDTOOLW, 0, (LPARAM)&tool);
        SendMessageW(g_tip, TTM_SETMAXTIPWIDTH, 0, Scale(520));
        SendMessageW(g_tip, TTM_SETDELAYTIME, TTDT_AUTOPOP, 20000);
        DragAcceptFiles(hwnd, TRUE);

        g_status = CreateWindowExW(0, STATUSCLASSNAMEW, nullptr, WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
            0, 0, 0, 0, hwnd, nullptr, g_instance, nullptr);
    }

    void Layout()
    {
        SendMessageW(g_toolbar, TB_AUTOSIZE, 0, 0);
        SendMessageW(g_status, WM_SIZE, 0, 0);

        RECT client, toolbar, status;
        GetClientRect(g_main, &client);
        GetWindowRect(g_toolbar, &toolbar);
        GetWindowRect(g_status, &status);
        int top = toolbar.bottom - toolbar.top;
        MoveWindow(g_list, 0, top, client.right, client.bottom - top - (status.bottom - status.top), TRUE);
        SetColumnWidths();

        int parts[2] = { client.right / 2, -1 };
        SendMessageW(g_status, SB_SETPARTS, 2, (LPARAM)parts);
        UpdateControls();
    }

    void LoadApplications()
    {
        wchar_t module[32768];
        GetModuleFileNameW(nullptr, module, 32768);
        std::wstring directory = module;
        directory.erase(directory.find_last_of(L'\\') + 1);
        g_listFile = directory + L"MuStart.xml";
        LogInit(directory + L"MuStart.log");
        LogMain(L"MuStart aberto");

        std::vector<AppEntry> list;
        LoadResult result = LoadList(g_listFile, list);
        if (result == LoadResult::Missing)
            result = LoadList(directory + L"StartUp.xml", list);    // lista do StartUp original
        if (result == LoadResult::Invalid)
            LogMain(L"Lista de aplicativos inválida ou corrompida", LogLevel::Error);
        if (result == LoadResult::Invalid)
            Ask(L"O XML é inválido ou está corrompido, o aplicativo criará um novo arquivo", L"Aviso", MB_OK | MB_ICONWARNING);

        for (const AppEntry& entry : list)
        {
            Row row;
            static_cast<AppEntry&>(row) = entry;
            row.id = g_nextId++;
            g_rows.push_back(row);
        }
    }

    LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (g_taskbarCreated && msg == g_taskbarCreated && g_tray)
        {
            AddTray();                       // o Explorer reiniciou
            return 0;
        }

        switch (msg)
        {
        case WM_CREATE:
            g_main = hwnd;
            CreateControls(hwnd);
            SetTimer(hwnd, TIMER_SECOND, 1000, nullptr);
            return 0;

        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED)
            {
                if (!g_tray)
                {
                    AddTray();
                    if (g_tray)              // sem ícone na bandeja, a janela não pode sumir
                    {
                        ShowWindow(hwnd, SW_HIDE);
                        Balloon(L"MuStart minimizado", L"Clique duas vezes aqui para exibir novamente.");
                    }
                }
            }
            else Layout();
            return 0;

        case WM_GETMINMAXINFO:
            ((MINMAXINFO*)lParam)->ptMinTrackSize = { Scale(480), Scale(240) };
            return 0;

        case WM_INITMENUPOPUP:
            if ((HMENU)wParam == g_fileMenu) FillMenu(g_fileMenu, 0);
            else if ((HMENU)wParam == g_appsMenu) FillMenu(g_appsMenu, 1);
            return 0;

        case WM_COMMAND:
        {
            if (HIWORD(wParam) > 1) break;
            switch (LOWORD(wParam))
            {
            case IDM_EXIT:     PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
            case IDM_ADD:      CmdAdd(); break;
            case IDM_REMOVE:   CmdRemove(); break;
            case IDM_STARTALL: CmdStartAll(); break;
            case IDM_STOPALL:  CmdStopAll(); break;
            case IDM_SHOWALL:  CmdShowHideAll(true); break;
            case IDM_HIDEALL:  CmdShowHideAll(false); break;
            case IDM_DELALL:   CmdDeleteAll(); break;
            case IDM_SETTINGS: CmdSettings(); break;
            case IDM_START:    CmdStart(); break;
            case IDM_STOP:     CmdStop(); break;
            case IDM_SHOW:     CmdShowHide(true); break;
            case IDM_HIDE:     CmdShowHide(false); break;
            case IDM_OPEN:     Restore(); break;
            case IDM_PROPS:    CmdProperties(); break;
            case IDM_UP:       MoveRow(g_selRow, g_selRow - 1); break;
            case IDM_DOWN:     MoveRow(g_selRow, g_selRow + 2); break;
            case IDM_FOLDER:   CmdOpenFolder(); break;
            case IDM_LOGS:     ShowLogWindow(hwnd, g_instance, g_font, g_dpi); break;
            }
            return 0;
        }

        case WM_DROPFILES:
            DropFiles((HDROP)wParam);
            return 0;

        case WM_NOTIFY:
        {
            NMHDR* header = (NMHDR*)lParam;
            if (header->hwndFrom == g_tip && header->code == TTN_GETDISPINFOW)
            {
                g_tipText.clear();
                if (g_tipRow >= 0 && g_tipRow < (int)g_rows.size() && !g_dragging)
                {
                    g_tipText = g_rows[g_tipRow].path;
                    if (!g_rows[g_tipRow].params.empty()) g_tipText += L"\nParâmetros: " + g_rows[g_tipRow].params;
                }
                ((NMTTDISPINFOW*)lParam)->lpszText = const_cast<wchar_t*>(g_tipText.c_str());
                return 0;
            }
            if (header->hwndFrom == g_list && header->code == NM_CUSTOMDRAW)
            {
                NMLVCUSTOMDRAW* draw = (NMLVCUSTOMDRAW*)lParam;
                if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT;
                if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT)
                {
                    DrawRow(draw->nmcd.hdc, (int)draw->nmcd.dwItemSpec);
                    return CDRF_SKIPDEFAULT;
                }
                if (draw->nmcd.dwDrawStage == CDDS_POSTPAINT) DrawDropMark(draw->nmcd.hdc);
                return CDRF_DODEFAULT;
            }
            // Colunas de largura fixa
            if (header->hwndFrom == ListView_GetHeader(g_list)) break;
            if (header->code == TTN_GETDISPINFOW)
            {
                NMTTDISPINFOW* tip = (NMTTDISPINFOW*)lParam;
                const wchar_t* text = L"";
                switch (header->idFrom)
                {
                case IDM_ADD:      text = L"Adicionar"; break;
                case IDM_REMOVE:   text = L"Remover"; break;
                case IDM_STARTALL: text = L"Iniciar Todos"; break;
                case IDM_STOPALL:  text = L"Parar Todos"; break;
                case IDM_SHOWALL:  text = L"Mostrar Todos"; break;
                case IDM_HIDEALL:  text = L"Ocultar Todos"; break;
                case IDM_DELALL:   text = L"Excluir Todos"; break;
                case IDM_PROPS:    text = L"Propriedades"; break;
                case IDM_LOGS:     text = L"Logs"; break;
                }
                tip->lpszText = const_cast<wchar_t*>(text);
            }
            break;
        }

        case WM_TIMER:
            if (wParam == TIMER_CHECK) BeginCheck();
            else if (wParam == TIMER_STEP) Step();
            else if (wParam == TIMER_SECOND) EverySecond();
            return 0;

        case WM_APP_CRASH:
        {
            std::wstring* text = (std::wstring*)lParam;
            UpdateControls();
            Ask(text->c_str(), L"Aviso", MB_OK | MB_ICONWARNING);
            delete text;
            return 0;
        }

        case WM_APP_TRAY:
            if (LOWORD(lParam) == WM_LBUTTONDBLCLK) Restore();
            else if (LOWORD(lParam) == WM_RBUTTONUP) ShowTrayMenu();
            return 0;

        case WM_CLOSE:
            if (g_monitoring) Error(L"Pare todos os aplicativos em execução antes de sair");
            else if (Ask(L"Fechar o MuStart?", L"Pergunta", MB_YESNO | MB_ICONQUESTION) == IDYES) DestroyWindow(hwnd);
            return 0;

        case WM_ENDSESSION:                  // nunca bloqueia o desligamento do Windows
            if (wParam)
            {
                LogMain(L"Windows está sendo desligado ou a sessão encerrada", LogLevel::Warning);
                StopMonitoring();
            }
            return 0;

        case WM_DESTROY:
            if (g_tray)
            {
                NOTIFYICONDATAW n = TrayData();
                Shell_NotifyIconW(NIM_DELETE, &n);
            }
            if (RunningCount() > 0)
                LogMain(L"Fechado com " + std::to_wstring(RunningCount()) + L" aplicativos ainda abertos", LogLevel::Warning);
            else LogMain(L"MuStart fechado");
            for (Row& r : g_rows) Release(r);  // os aplicativos continuam abertos
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int show)
{
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Global\\MuStart-7C0E3D52-4B8A-4E55-9C1F-2A6B0D9E5F31");
    DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS || (!mutex && error == ERROR_ACCESS_DENIED))
    {
        MessageBoxW(nullptr, L"MuStart já está em execução!", AppName, MB_OK | MB_ICONERROR);
        return 0;
    }

    g_instance = instance;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX controls = { sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_UPDOWN_CLASS };
    InitCommonControlsEx(&controls);

    HDC screen = GetDC(nullptr);
    g_dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);

    NONCLIENTMETRICSW metrics = { sizeof(metrics) };
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
    g_font = CreateFontIndirectW(&metrics.lfMessageFont);

    CreateGlyphs();
    g_icon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP));
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = MainProc;
    wc.hInstance = instance;
    wc.hIcon = g_icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = WindowClass;
    RegisterClassExW(&wc);

    RECT rc = { 0, 0, Scale(680), Scale(320) };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, TRUE);
    int width = rc.right - rc.left, height = rc.bottom - rc.top;

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);

    CreateWindowExW(0, WindowClass, AppName, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        (work.left + work.right - width) / 2, (work.top + work.bottom - height) / 2, width, height,
        nullptr, CreateMainMenu(), instance, nullptr);

    g_settings = LoadSettings();
    ShowWindow(g_main, show);
    LoadApplications();
    UpdateControls();
    SetFocus(g_list);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (LogWindow() && IsDialogMessageW(LogWindow(), &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return (int)msg.wParam;
}
