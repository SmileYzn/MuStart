#include "config.h"
#include <cwchar>

namespace
{
    const wchar_t* const RegKey = L"SOFTWARE\\MuStart";
    const wchar_t* const LegacyRegKey = L"SOFTWARE\\StartUp";   // versão original em C#

    std::wstring FromUtf8(const std::string& s)
    {
        if (s.empty()) return L"";
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
        return w;
    }

    std::string ToUtf8(const std::wstring& w)
    {
        if (w.empty()) return "";
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }

    std::wstring Escape(const std::wstring& in)
    {
        std::wstring out;
        for (wchar_t c : in)
        {
            switch (c)
            {
            case L'&':  out += L"&amp;";  break;
            case L'<':  out += L"&lt;";   break;
            case L'>':  out += L"&gt;";   break;
            case L'"':  out += L"&quot;"; break;
            case L'\t': out += L"&#x9;";  break;
            case L'\r': out += L"&#xD;";  break;
            case L'\n': out += L"&#xA;";  break;
            default:    out += c;
            }
        }
        return out;
    }

    bool Unescape(const std::wstring& in, std::wstring& out)
    {
        out.clear();
        for (size_t i = 0; i < in.size(); i++)
        {
            if (in[i] != L'&') { out += in[i]; continue; }

            size_t end = in.find(L';', i);
            if (end == std::wstring::npos) return false;
            std::wstring name = in.substr(i + 1, end - i - 1);

            if (name == L"amp") out += L'&';
            else if (name == L"lt") out += L'<';
            else if (name == L"gt") out += L'>';
            else if (name == L"quot") out += L'"';
            else if (name == L"apos") out += L'\'';
            else if (name.size() > 1 && name[0] == L'#')
            {
                bool hex = name[1] == L'x';
                unsigned long cp = wcstoul(name.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10);
                if (cp == 0 || cp > 0x10FFFF) return false;
                if (cp > 0xFFFF)
                {
                    cp -= 0x10000;
                    out += (wchar_t)(0xD800 + (cp >> 10));
                    out += (wchar_t)(0xDC00 + (cp & 0x3FF));
                }
                else out += (wchar_t)cp;
            }
            else return false;
            i = end;
        }
        return true;
    }

    bool IsSpace(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; }

    // Lê o XML <Raiz><Process Run="" Path="" Parameters=""/></Raiz>
    bool Parse(const std::wstring& xml, std::vector<AppEntry>& list)
    {
        size_t i = 0;
        std::vector<std::wstring> open;
        bool hasRoot = false;

        while ((i = xml.find(L'<', i)) != std::wstring::npos)
        {
            if (xml.compare(i, 4, L"<!--") == 0)
            {
                i = xml.find(L"-->", i + 4);
                if (i == std::wstring::npos) return false;
                continue;
            }
            if (xml.compare(i, 2, L"<?") == 0 || xml.compare(i, 2, L"<!") == 0)
            {
                i = xml.find(L'>', i);
                if (i == std::wstring::npos) return false;
                continue;
            }

            bool closing = i + 1 < xml.size() && xml[i + 1] == L'/';
            i += closing ? 2 : 1;

            size_t start = i;
            while (i < xml.size() && !IsSpace(xml[i]) && xml[i] != L'>' && xml[i] != L'/') i++;
            std::wstring name = xml.substr(start, i - start);

            AppEntry entry;
            bool selfClosing = false;

            for (;;)
            {
                while (i < xml.size() && IsSpace(xml[i])) i++;
                if (i >= xml.size()) return false;
                if (xml[i] == L'>') { i++; break; }
                if (xml[i] == L'/') { selfClosing = true; i++; continue; }

                size_t eq = xml.find(L'=', i);
                if (eq == std::wstring::npos) return false;
                std::wstring attr = xml.substr(i, eq - i);
                while (!attr.empty() && IsSpace(attr.back())) attr.pop_back();

                size_t q = eq + 1;
                while (q < xml.size() && IsSpace(xml[q])) q++;
                if (q >= xml.size() || (xml[q] != L'"' && xml[q] != L'\'')) return false;
                size_t qe = xml.find(xml[q], q + 1);
                if (qe == std::wstring::npos) return false;

                std::wstring value;
                if (!Unescape(xml.substr(q + 1, qe - q - 1), value)) return false;

                if (attr == L"Run") entry.run = _wcsicmp(value.c_str(), L"true") == 0;
                else if (attr == L"Name") entry.name = value;
                else if (attr == L"Path") entry.path = value;
                else if (attr == L"Parameters") entry.params = value;
                i = qe + 1;
            }

            if (closing)
            {
                if (open.empty() || open.back() != name) return false;
                open.pop_back();
                continue;
            }

            if (open.size() == 1 && name == L"Process") list.push_back(entry);
            if (open.empty())
            {
                if (hasRoot) return false;
                hasRoot = true;
            }
            if (!selfClosing) open.push_back(name);
        }

        return hasRoot && open.empty();
    }

    bool ReadDword(const wchar_t* key, const wchar_t* name, DWORD& value)
    {
        DWORD size = sizeof(value);
        return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
    }

    bool ReadString(const wchar_t* key, const wchar_t* name, std::wstring& value)
    {
        wchar_t buffer[64] = {};
        DWORD size = sizeof(buffer);
        if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) return false;
        value = buffer;
        return true;
    }
}

LoadResult LoadList(const std::wstring& file, std::vector<AppEntry>& list)
{
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? LoadResult::Missing : LoadResult::Invalid;
    }

    std::string data;
    char buffer[4096];
    DWORD read = 0;
    BOOL ok;
    while ((ok = ReadFile(h, buffer, sizeof(buffer), &read, nullptr)) && read > 0 && data.size() < 8 * 1024 * 1024)
        data.append(buffer, read);
    CloseHandle(h);
    if (!ok) return LoadResult::Invalid;

    if (data.compare(0, 3, "\xEF\xBB\xBF") == 0) data.erase(0, 3);

    std::vector<AppEntry> parsed;
    if (!Parse(FromUtf8(data), parsed)) return LoadResult::Invalid;
    list = parsed;
    return LoadResult::Ok;
}

bool SaveList(const std::wstring& file, const std::vector<AppEntry>& list)
{
    std::wstring xml = L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<StartUp>\r\n";
    for (const AppEntry& e : list)
    {
        xml += L"  <Process Run=\"";
        xml += e.run ? L"true" : L"false";
        if (!e.name.empty()) xml += L"\" Name=\"" + Escape(e.name);
        xml += L"\" Path=\"" + Escape(e.path) + L"\" Parameters=\"" + Escape(e.params) + L"\" />\r\n";
    }
    xml += L"</StartUp>\r\n";

    std::string data = "\xEF\xBB\xBF" + ToUtf8(xml);

    // Grava em arquivo temporário e troca, para não corromper a lista se faltar energia
    std::wstring temp = file + L".tmp";
    HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &written, nullptr) && written == data.size();
    ok = FlushFileBuffers(h) && ok;
    CloseHandle(h);

    if (ok) ok = MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileW(temp.c_str());
    return ok;
}

Settings LoadSettings()
{
    Settings s;

    // Sem configurações próprias, aproveita as do StartUp original
    DWORD probe = 0;
    const wchar_t* key = ReadDword(RegKey, L"CheckDelay", probe) ? RegKey : LegacyRegKey;

    DWORD value = 0;
    if (ReadDword(key, L"CheckDelay", value) && value >= 1000 && value <= 3600000) s.checkInterval = (int)value;
    if (ReadDword(key, L"StartDelay", value) && value <= 600000) s.startDelay = (int)value;

    std::wstring mode;
    if (ReadString(key, L"WindowMode", mode))
    {
        if (mode == L"Hide") s.mode = WindowMode::Hide;
        else if (mode == L"Minimize") s.mode = WindowMode::Minimize;
    }
    return s;
}

bool SaveSettings(const Settings& s)
{
    DWORD interval = (DWORD)s.checkInterval;
    DWORD delay = (DWORD)s.startDelay;
    const wchar_t* mode = s.mode == WindowMode::Hide ? L"Hide" : s.mode == WindowMode::Minimize ? L"Minimize" : L"Show";

    return RegSetKeyValueW(HKEY_CURRENT_USER, RegKey, L"CheckDelay", REG_DWORD, &interval, sizeof(interval)) == ERROR_SUCCESS
        && RegSetKeyValueW(HKEY_CURRENT_USER, RegKey, L"StartDelay", REG_DWORD, &delay, sizeof(delay)) == ERROR_SUCCESS
        && RegSetKeyValueW(HKEY_CURRENT_USER, RegKey, L"WindowMode", REG_SZ, mode, (DWORD)((wcslen(mode) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
