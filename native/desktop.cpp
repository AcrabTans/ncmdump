#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <wrl/client.h>
#include "resource.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

struct Preview {
    wchar_t title[256], artist[256], album[256], codec[16];
    unsigned kbps, rate, channels, depth;
    double seconds;
};
extern "C" int inspect_track(const wchar_t*, Preview*, wchar_t*, size_t);
extern "C" int convert_track(const wchar_t*, const wchar_t*, unsigned, wchar_t*, size_t);
extern "C" int check_target_directory(const wchar_t*, wchar_t*, size_t);

namespace {
constexpr auto WindowClass = L"NcmToMp3.Desktop";
constexpr UINT ResultMessage = WM_APP + 1;
constexpr UINT BeginMessage = WM_APP + 2;
constexpr COLORREF Background = RGB(242, 246, 246);
constexpr COLORREF Ink = RGB(21, 40, 44);
constexpr COLORREF Secondary = RGB(75, 96, 99);
constexpr COLORREF Accent = RGB(0, 99, 86);
constexpr COLORREF Border = RGB(215, 226, 225);
constexpr COLORREF White = RGB(255, 255, 255);

enum Control { AddFolder = 100, AddFiles, Remove, Recurse, Output, ChangeOutput, Rate, Convert, OpenOutput, Queue };
enum class Status { Ready, Unreadable, Converting, Done, Failed };

struct Row {
    fs::path path;
    Preview info{};
    Status status = Status::Ready;
    std::wstring message;
};

struct Event {
    enum Kind { Scanned, Started, Converted, ScanDone, OutputChanged, OutputRejected, ConvertDone } kind;
    Row row;
    size_t index = 0;
    bool success = false;
    explicit Event(Kind type) : kind(type) {}
};

struct State {
    HWND window{};
    HWND title{}, subtitle{}, queue_title{}, output_label{}, rate_label{};
    HWND add_folder{}, add_files{}, remove{}, recurse{}, list{}, detail{}, output{}, change_output{};
    HWND rate{}, convert{}, open_output{}, progress{}, status{};
    HFONT regular{}, compact{}, heading{}, section{};
    HBRUSH background = CreateSolidBrush(Background);
    HBRUSH white = CreateSolidBrush(White);
    UINT dpi = 96;
    fs::path target;
    std::vector<Row> rows;
    bool working = false;
    bool target_custom = false;
    bool target_redirected = false;
    size_t completed = 0, failed = 0, total = 0;
    size_t first_failed = 0;
    ~State() {
        for (auto font : {regular, compact, heading, section}) if (font) DeleteObject(font);
        DeleteObject(background);
        DeleteObject(white);
    }
};

int px(const State& s, int value) { return MulDiv(value, s.dpi, 96); }

std::wstring fallback(const wchar_t* value) { return *value ? value : L"—"; }

std::wstring basename(const fs::path& path) { return path.filename().wstring(); }

std::wstring duration(double seconds) {
    if (seconds < 0) return L"—";
    const auto whole = static_cast<unsigned>(std::round(seconds));
    wchar_t text[32];
    swprintf_s(text, L"%u:%02u", whole / 60, whole % 60);
    return text;
}

const wchar_t* status_name(Status status) {
    switch (status) {
        case Status::Ready: return L"待转换";
        case Status::Unreadable: return L"识别失败";
        case Status::Converting: return L"转换中";
        case Status::Done: return L"已完成";
        case Status::Failed: return L"转换失败";
    }
    return L"";
}

void cell(HWND list, int index, int column, std::wstring text) {
    ListView_SetItemText(list, index, column, text.data());
}

void refresh_row(State& s, size_t index, bool insert) {
    const auto& row = s.rows[index];
    const auto& info = row.info;
    const auto line = static_cast<int>(index);
    std::wstring track = *info.title ? info.title : basename(row.path);
    if (insert) {
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = line;
        item.pszText = track.data();
        ListView_InsertItem(s.list, &item);
    } else {
        cell(s.list, line, 0, track);
    }
    std::wstring sampling = info.rate ? std::to_wstring(info.rate) + L" Hz" : L"—";
    if (info.depth) sampling += L" / " + std::to_wstring(info.depth) + L" bit";
    cell(s.list, line, 1, fallback(info.artist));
    cell(s.list, line, 2, fallback(info.codec));
    cell(s.list, line, 3, duration(row.status == Status::Unreadable ? -1 : info.seconds));
    cell(s.list, line, 4, info.kbps ? std::to_wstring(info.kbps) + L" kbps" : L"—");
    cell(s.list, line, 5, sampling);
    cell(s.list, line, 6, info.channels ? std::to_wstring(info.channels) : L"—");
    cell(s.list, line, 7, status_name(row.status));
}

void show_detail(State& s) {
    const int selected = ListView_GetNextItem(s.list, -1, LVNI_SELECTED);
    if (selected < 0 || static_cast<size_t>(selected) >= s.rows.size()) {
        SetWindowTextW(s.detail, L"选择一行查看专辑、源文件和转换结果。");
        return;
    }
    const Row& row = s.rows[static_cast<size_t>(selected)];
    std::wstring text = L"源文件  " + row.path.wstring();
    if (row.status == Status::Done) text += L"\r\n已保存  " + row.message;
    else if (!row.message.empty()) text += L"\r\n" + row.message;
    else if (*row.info.album) text += L"\r\n专辑  " + std::wstring(row.info.album);
    SetWindowTextW(s.detail, text.c_str());
}

void update_controls(State& s) {
    const bool can_convert = std::any_of(s.rows.begin(), s.rows.end(), [](const auto& row) {
        return row.status == Status::Ready || row.status == Status::Failed;
    });
    for (HWND item : {s.add_folder, s.add_files, s.change_output, s.rate, s.recurse}) {
        EnableWindow(item, !s.working);
    }
    EnableWindow(s.convert, !s.working && can_convert && !s.target.empty());
    EnableWindow(s.remove, !s.working && ListView_GetSelectedCount(s.list) != 0);
    std::error_code error;
    EnableWindow(s.open_output, !s.working && fs::is_directory(s.target, error));
    const auto caption = L"转换列表  ·  " + std::to_wstring(s.rows.size()) + L" 个文件";
    SetWindowTextW(s.queue_title, caption.c_str());
}

void show_status(State& s, const std::wstring& text) { SetWindowTextW(s.status, text.c_str()); }

void set_target(State& s, const fs::path& target) {
    s.target = target;
    SetWindowTextW(s.output, s.target.c_str());
    update_controls(s);
}

std::vector<fs::path> choose(HWND owner, bool folder, const wchar_t* title, const fs::path& initial = {}) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return {};
    FILEOPENDIALOGOPTIONS options{};
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
        (folder ? FOS_PICKFOLDERS : (FOS_FILEMUSTEXIST | FOS_ALLOWMULTISELECT)));
    dialog->SetTitle(title);
    COMDLG_FILTERSPEC types[] = {{L"网易云音乐文件 (*.ncm)", L"*.ncm"}};
    if (!folder) dialog->SetFileTypes(1, types);
    if (!initial.empty()) {
        ComPtr<IShellItem> start;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&start)))) dialog->SetFolder(start.Get());
    }
    if (FAILED(dialog->Show(owner))) return {};
    ComPtr<IShellItemArray> items;
    if (FAILED(dialog->GetResults(&items))) return {};
    DWORD count = 0;
    items->GetCount(&count);
    std::vector<fs::path> paths;
    for (DWORD index = 0; index < count; ++index) {
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(items->GetItemAt(index, &item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            paths.emplace_back(path);
            CoTaskMemFree(path);
        }
    }
    return paths;
}

std::wstring key_for(const fs::path& path) {
    auto text = path.lexically_normal().wstring();
    CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

void publish(HWND window, std::unique_ptr<Event> event) {
    if (PostMessageW(window, ResultMessage, 0, reinterpret_cast<LPARAM>(event.get()))) event.release();
}

void find_files(const fs::path& path, bool recurse, std::vector<fs::path>& results, unsigned& skipped) {
    std::error_code error;
    const auto attributes = fs::status(path, error);
    if (error) { ++skipped; return; }
    if (fs::is_regular_file(attributes)) {
        if (_wcsicmp(path.extension().c_str(), L".ncm") == 0) results.push_back(path);
        return;
    }
    if (!fs::is_directory(attributes)) return;
    const auto flags = fs::directory_options::skip_permission_denied;
    if (recurse) {
        for (fs::recursive_directory_iterator it(path, flags, error), end; !error && it != end; it.increment(error)) {
            std::error_code kind_error;
            if (it->is_regular_file(kind_error) && _wcsicmp(it->path().extension().c_str(), L".ncm") == 0)
                results.push_back(it->path());
        }
    } else {
        for (fs::directory_iterator it(path, flags, error), end; !error && it != end; it.increment(error)) {
            std::error_code kind_error;
            if (it->is_regular_file(kind_error) && _wcsicmp(it->path().extension().c_str(), L".ncm") == 0)
                results.push_back(it->path());
        }
    }
    if (error) ++skipped;
}

void scan(State& s, std::vector<fs::path> paths) {
    if (s.working || paths.empty()) return;
    std::set<std::wstring> existing;
    for (const Row& row : s.rows) existing.insert(key_for(row.path));
    if (s.target.empty()) {
        std::error_code error;
        fs::path base = fs::is_directory(paths.front(), error) ? paths.front() : paths.front().parent_path();
        set_target(s, base / L"MP3");
    }
    s.working = true;
    update_controls(s);
    show_status(s, L"正在识别 NCM 文件…");
    SendMessageW(s.progress, PBM_SETPOS, 0, 0);
    const bool recurse = SendMessageW(s.recurse, BM_GETCHECK, 0, 0) == BST_CHECKED;
    std::thread([window = s.window, paths = std::move(paths), recurse, existing = std::move(existing)]() mutable {
        auto done = std::make_unique<Event>(Event::ScanDone);
        unsigned skipped = 0;
        unsigned added = 0;
        try {
            std::vector<fs::path> files;
            for (const auto& path : paths) find_files(path, recurse, files, skipped);
            std::sort(files.begin(), files.end());
            for (auto& file : files) {
                std::error_code error;
                auto canonical = fs::canonical(file, error);
                if (!error) {
                    auto native = canonical.wstring();
                    if (native.rfind(L"\\\\?\\UNC\\", 0) == 0) canonical = L"\\\\" + native.substr(8);
                    else if (native.rfind(L"\\\\?\\", 0) == 0) canonical = native.substr(4);
                    file = std::move(canonical);
                }
                if (!existing.insert(key_for(file)).second) continue;
                auto event = std::make_unique<Event>(Event::Scanned);
                event->row.path = file;
                wchar_t message[1024]{};
                if (!inspect_track(file.c_str(), &event->row.info, message, std::size(message))) {
                    event->row.status = Status::Unreadable;
                    event->row.message = message;
                }
                publish(window, std::move(event));
                ++added;
            }
        } catch (const std::exception&) {
            ++skipped;
        }
        done->row.message = added ? L"已识别 " + std::to_wstring(added) + L" 个新文件。" : L"没有找到新的 NCM 文件。";
        if (skipped) done->row.message += L" 有路径无法读取。";
        publish(window, std::move(done));
    }).detach();
}

void begin_conversion(State& s) {
    if (s.working || s.target.empty()) return;
    std::vector<std::pair<size_t, fs::path>> tasks;
    for (size_t index = 0; index < s.rows.size(); ++index) {
        const auto& row = s.rows[index];
        if (row.status == Status::Ready || row.status == Status::Failed)
            tasks.emplace_back(index, row.path);
    }
    if (tasks.empty()) return;
    const auto bitrate_index = SendMessageW(s.rate, CB_GETCURSEL, 0, 0);
    const unsigned bitrate = bitrate_index == 0 ? 192 : bitrate_index == 1 ? 256 : 320;
    s.total = tasks.size();
    s.completed = s.failed = 0;
    s.target_redirected = false;
    s.working = true;
    update_controls(s);
    show_status(s, L"正在检查目标文件夹…");
    SendMessageW(s.progress, PBM_SETRANGE32, 0, static_cast<LPARAM>(s.total));
    SendMessageW(s.progress, PBM_SETPOS, 0, 0);
    std::thread([window = s.window, tasks = std::move(tasks), target = s.target, custom = s.target_custom, bitrate]() mutable {
        wchar_t target_error[4096]{};
        if (!check_target_directory(target.c_str(), target_error, std::size(target_error))) {
            fs::path fallback_target;
            if (!custom) {
                wchar_t exe[32768];
                const auto count = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
                if (count && count < std::size(exe))
                    fallback_target = fs::path(exe).parent_path() / L"MP3";
            }
            wchar_t fallback_error[4096]{};
            if (fallback_target.empty() || key_for(fallback_target) == key_for(target) ||
                !check_target_directory(fallback_target.c_str(), fallback_error, std::size(fallback_error))) {
                auto rejected = std::make_unique<Event>(Event::OutputRejected);
                rejected->row.message = target_error;
                publish(window, std::move(rejected));
                return;
            }
            target = std::move(fallback_target);
            auto changed = std::make_unique<Event>(Event::OutputChanged);
            changed->row.path = target;
            publish(window, std::move(changed));
        }
        for (const auto& [index, input] : tasks) {
            auto start = std::make_unique<Event>(Event::Started);
            start->index = index;
            publish(window, std::move(start));
            auto result = std::make_unique<Event>(Event::Converted);
            result->index = index;
            wchar_t message[2048]{};
            result->success = convert_track(input.c_str(), target.c_str(), bitrate, message, std::size(message)) != 0;
            result->row.message = message;
            publish(window, std::move(result));
        }
        publish(window, std::make_unique<Event>(Event::ConvertDone));
    }).detach();
}

void receive(State& s, Event& event) {
    switch (event.kind) {
        case Event::Scanned:
            s.rows.push_back(std::move(event.row));
            refresh_row(s, s.rows.size() - 1, true);
            update_controls(s);
            break;
        case Event::Started:
            s.rows[event.index].status = Status::Converting;
            s.rows[event.index].message.clear();
            refresh_row(s, event.index, false);
            show_detail(s);
            show_status(s, L"正在转换 " + std::to_wstring(s.completed + 1) + L" / " + std::to_wstring(s.total)
                + L"    " + basename(s.rows[event.index].path));
            break;
        case Event::Converted: {
            Row& row = s.rows[event.index];
            row.status = event.success ? Status::Done : Status::Failed;
            row.message = std::move(event.row.message);
            ++s.completed;
            if (!event.success) {
                if (s.failed == 0) s.first_failed = event.index;
                ++s.failed;
            }
            SendMessageW(s.progress, PBM_SETPOS, static_cast<WPARAM>(s.completed), 0);
            refresh_row(s, event.index, false);
            show_detail(s);
            break;
        }
        case Event::ScanDone:
            s.working = false;
            update_controls(s);
            show_status(s, event.row.message);
            if (ListView_GetItemCount(s.list) && !ListView_GetSelectedCount(s.list))
                ListView_SetItemState(s.list, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            break;
        case Event::OutputChanged:
            s.target_redirected = true;
            set_target(s, event.row.path);
            break;
        case Event::OutputRejected:
            s.working = false;
            update_controls(s);
            show_status(s, L"目标文件夹无法写入，请点「更改…」选择其他目录。");
            SetWindowTextW(s.detail, event.row.message.c_str());
            SetFocus(s.change_output);
            break;
        case Event::ConvertDone:
            s.working = false;
            update_controls(s);
            if (s.failed) {
                ListView_SetItemState(s.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
                const int index = static_cast<int>(s.first_failed);
                ListView_SetItemState(s.list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_EnsureVisible(s.list, index, FALSE);
                show_detail(s);
            }
            show_status(s, (s.target_redirected ? L"已改用程序旁的 MP3 文件夹。成功 " : L"转换结束。成功 ")
                + std::to_wstring(s.completed - s.failed) + L" 个，失败 " + std::to_wstring(s.failed) + L" 个。");
            break;
    }
}

void remove_selection(State& s) {
    if (s.working) return;
    std::vector<size_t> positions;
    for (int index = ListView_GetNextItem(s.list, -1, LVNI_SELECTED); index >= 0;
         index = ListView_GetNextItem(s.list, index, LVNI_SELECTED)) positions.push_back(static_cast<size_t>(index));
    for (auto iterator = positions.rbegin(); iterator != positions.rend(); ++iterator) {
        s.rows.erase(s.rows.begin() + static_cast<std::ptrdiff_t>(*iterator));
        ListView_DeleteItem(s.list, static_cast<int>(*iterator));
    }
    show_detail(s);
    update_controls(s);
}

HWND create(State& s, const wchar_t* type, const wchar_t* name, DWORD style, int id = 0, DWORD ex = 0) {
    return CreateWindowExW(ex, type, name, WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1, s.window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
}

LRESULT CALLBACK queue_callback(HWND list, UINT message, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
    if (message == WM_DROPFILES) return SendMessageW(GetParent(list), message, wparam, lparam);
    return DefSubclassProc(list, message, wparam, lparam);
}

void fonts(State& s) {
    HFONT previous[] = {s.regular, s.compact, s.heading, s.section};
    const auto make = [&](int height, int weight) {
        return CreateFontW(-px(s, height), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FF_SWISS, L"Microsoft YaHei UI");
    };
    s.regular = make(14, FW_NORMAL);
    s.compact = make(13, FW_NORMAL);
    s.heading = make(30, FW_BOLD);
    s.section = make(15, FW_BOLD);
    for (HWND widget : {s.add_folder, s.add_files, s.remove, s.recurse, s.list, s.output, s.change_output,
            s.rate, s.convert, s.open_output}) SendMessageW(widget, WM_SETFONT, reinterpret_cast<WPARAM>(s.regular), TRUE);
    for (HWND widget : {s.subtitle, s.detail, s.status, s.output_label, s.rate_label})
        SendMessageW(widget, WM_SETFONT, reinterpret_cast<WPARAM>(s.compact), TRUE);
    SendMessageW(s.title, WM_SETFONT, reinterpret_cast<WPARAM>(s.heading), TRUE);
    SendMessageW(s.queue_title, WM_SETFONT, reinterpret_cast<WPARAM>(s.section), TRUE);
    for (auto font : previous) if (font) DeleteObject(font);
}

void create_controls(State& s) {
    s.title = create(s, L"STATIC", L"NCM 转 MP3", SS_LEFT);
    s.subtitle = create(s, L"STATIC", L"拖入 NCM 文件，或选择源文件夹。识别完成后即可转换。", SS_LEFT);
    s.add_folder = create(s, L"BUTTON", L"选择文件夹", WS_TABSTOP, AddFolder);
    s.add_files = create(s, L"BUTTON", L"添加文件", WS_TABSTOP, AddFiles);
    s.remove = create(s, L"BUTTON", L"移出选中项", WS_TABSTOP, Remove);
    s.recurse = create(s, L"BUTTON", L"包含子文件夹", BS_AUTOCHECKBOX | WS_TABSTOP, Recurse);
    s.queue_title = create(s, L"STATIC", L"", SS_LEFT);
    s.list = create(s, WC_LISTVIEWW, L"", LVS_REPORT | LVS_SHOWSELALWAYS | WS_TABSTOP, Queue, WS_EX_CLIENTEDGE);
    SetWindowSubclass(s.list, queue_callback, 1, 0);
    DragAcceptFiles(s.list, TRUE);
    ListView_SetExtendedListViewStyle(s.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    ListView_SetTextColor(s.list, Ink);
    ListView_SetBkColor(s.list, White);
    ListView_SetTextBkColor(s.list, CLR_NONE);
    SetWindowTheme(s.list, L"Explorer", nullptr);
    const wchar_t* headings[] = {L"曲目", L"艺人", L"内封格式", L"时长", L"源码率", L"采样率 / 位深", L"声道", L"状态"};
    for (int i = 0; i < static_cast<int>(std::size(headings)); ++i) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_FMT;
        column.fmt = LVCFMT_LEFT;
        column.pszText = const_cast<wchar_t*>(headings[i]);
        ListView_InsertColumn(s.list, i, &column);
    }
    s.detail = create(s, L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP);
    s.output_label = create(s, L"STATIC", L"目标文件夹", SS_LEFT);
    s.output = create(s, L"EDIT", L"", ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP, Output, WS_EX_CLIENTEDGE);
    s.change_output = create(s, L"BUTTON", L"更改…", WS_TABSTOP, ChangeOutput);
    s.open_output = create(s, L"BUTTON", L"打开文件夹", WS_TABSTOP, OpenOutput);
    s.rate_label = create(s, L"STATIC", L"FLAC 转 MP3 码率", SS_LEFT);
    s.rate = create(s, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, Rate);
    for (const auto text : {L"192 kbps", L"256 kbps", L"320 kbps"})
        SendMessageW(s.rate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    SendMessageW(s.rate, CB_SETCURSEL, 2, 0);
    s.convert = create(s, L"BUTTON", L"开始转换", BS_OWNERDRAW | WS_TABSTOP, Convert);
    s.progress = create(s, PROGRESS_CLASSW, L"", PBS_SMOOTH);
    s.status = create(s, L"STATIC", L"等待添加文件", SS_LEFT | SS_ENDELLIPSIS);
    fonts(s);
    show_detail(s);
    update_controls(s);
}

void layout(State& s) {
    RECT client{};
    GetClientRect(s.window, &client);
    const int width = MulDiv(client.right, 96, s.dpi);
    const int height = MulDiv(client.bottom, 96, s.dpi);
    const auto position = [&](HWND widget, int x, int y, int w, int h) {
        MoveWindow(widget, px(s, x), px(s, y), px(s, w), px(s, h), TRUE);
    };
    constexpr int pad = 24;
    const int inner = width - 2 * pad;
    position(s.title, pad, 19, inner, 45);
    position(s.subtitle, pad + 1, 66, inner, 22);
    position(s.add_folder, pad, 101, 112, 34);
    position(s.add_files, pad + 120, 101, 96, 34);
    position(s.remove, pad + 224, 101, 106, 34);
    position(s.recurse, pad + 344, 101, 135, 34);
    position(s.queue_title, pad + 1, 149, inner, 23);
    position(s.list, pad, 177, inner, (std::max)(80, height - 329));
    const int fixed_width = 115 + 80 + 66 + 99 + 147 + 54 + 98;
    const int widths[] = {(std::max)(125, inner - fixed_width - 22), 115, 80, 66, 99, 147, 54, 98};
    for (int i = 0; i < static_cast<int>(std::size(widths)); ++i) ListView_SetColumnWidth(s.list, i, px(s, widths[i]));
    position(s.detail, pad + 3, height - 145, inner - 6, 37);
    position(s.output_label, pad, height - 99, 72, 19);
    position(s.output, pad + 74, height - 105, inner - 293, 28);
    position(s.change_output, width - pad - 211, height - 105, 84, 28);
    position(s.open_output, width - pad - 119, height - 105, 119, 28);
    position(s.rate_label, pad, height - 55, 116, 22);
    position(s.rate, pad + 119, height - 60, 106, 130);
    position(s.status, pad + 239, height - 61, inner - 382, 20);
    position(s.progress, pad + 239, height - 37, inner - 382, 6);
    position(s.convert, width - pad - 128, height - 62, 128, 36);
    InvalidateRect(s.window, nullptr, TRUE);
}

void paint_button(State& s, const DRAWITEMSTRUCT& item) {
    const bool enabled = !(item.itemState & ODS_DISABLED);
    const auto fill = enabled ? ((item.itemState & ODS_SELECTED) ? RGB(0, 74, 65) : Accent) : RGB(223, 232, 231);
    const HBRUSH brush = CreateSolidBrush(fill);
    FillRect(item.hDC, &item.rcItem, brush);
    DeleteObject(brush);
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, enabled ? White : Secondary);
    const auto old = SelectObject(item.hDC, s.section);
    RECT text = item.rcItem;
    DrawTextW(item.hDC, L"开始转换", -1, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(item.hDC, old);
    if (item.itemState & ODS_FOCUS) {
        InflateRect(&text, -4, -4);
        DrawFocusRect(item.hDC, &text);
    }
}

LRESULT callback(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* s = reinterpret_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        s = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        s->window = window;
        s->dpi = GetDpiForWindow(window);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
    }
    if (!s) return DefWindowProcW(window, message, wparam, lparam);
    switch (message) {
        case WM_CREATE:
            create_controls(*s);
            DragAcceptFiles(window, TRUE);
            return 0;
        case WM_SIZE:
            if (s->list && wparam != SIZE_MINIMIZED) layout(*s);
            return 0;
        case WM_DPICHANGED: {
            s->dpi = HIWORD(wparam);
            fonts(*s);
            const RECT& bounds = *reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto& dimensions = *reinterpret_cast<MINMAXINFO*>(lparam);
            dimensions.ptMinTrackSize = {px(*s, 860), px(*s, 545)};
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(window, &paint);
            RECT bounds{};
            GetClientRect(window, &bounds);
            const HBRUSH rule = CreateSolidBrush(Border);
            RECT divider{px(*s, 24), bounds.bottom - px(*s, 70), bounds.right - px(*s, 24), bounds.bottom - px(*s, 70) + 1};
            FillRect(dc, &divider, rule);
            DeleteObject(rule);
            EndPaint(window, &paint);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            const auto dc = reinterpret_cast<HDC>(wparam);
            const auto widget = reinterpret_cast<HWND>(lparam);
            if (widget == s->output) {
                SetBkColor(dc, White);
                SetTextColor(dc, Ink);
                return reinterpret_cast<LRESULT>(s->white);
            }
            SetBkColor(dc, Background);
            SetTextColor(dc, widget == s->title || widget == s->queue_title ? Ink : Secondary);
            return reinterpret_cast<LRESULT>(s->background);
        }
        case WM_DRAWITEM:
            if (wparam == Convert) {
                paint_button(*s, *reinterpret_cast<DRAWITEMSTRUCT*>(lparam));
                return TRUE;
            }
            break;
        case WM_NOTIFY: {
            const auto& header = *reinterpret_cast<NMHDR*>(lparam);
            if (header.hwndFrom != s->list) break;
            if (header.code == LVN_ITEMCHANGED) {
                show_detail(*s);
                EnableWindow(s->remove, !s->working && ListView_GetSelectedCount(s->list));
            } else if (header.code == LVN_KEYDOWN &&
                       reinterpret_cast<NMLVKEYDOWN*>(lparam)->wVKey == VK_DELETE) {
                remove_selection(*s);
            }
            break;
        }
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case AddFolder:
                    if (HIWORD(wparam) == BN_CLICKED) scan(*s, choose(window, true, L"选择包含 NCM 文件的文件夹"));
                    return 0;
                case AddFiles:
                    if (HIWORD(wparam) == BN_CLICKED) scan(*s, choose(window, false, L"添加 NCM 文件"));
                    return 0;
                case ChangeOutput:
                    if (HIWORD(wparam) == BN_CLICKED) {
                        const auto paths = choose(window, true, L"选择 MP3 目标文件夹", s->target);
                        if (!paths.empty()) {
                            s->target_custom = true;
                            set_target(*s, paths.front());
                        }
                    }
                    return 0;
                case OpenOutput:
                    if (HIWORD(wparam) == BN_CLICKED) ShellExecuteW(window, L"open", s->target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                case Remove: remove_selection(*s); return 0;
                case Convert: begin_conversion(*s); return 0;
            }
            break;
        case WM_DROPFILES: {
            const auto drop = reinterpret_cast<HDROP>(wparam);
            std::vector<fs::path> paths;
            const auto count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const auto length = DragQueryFileW(drop, i, nullptr, 0);
                std::wstring path(static_cast<size_t>(length) + 1, L'\0');
                DragQueryFileW(drop, i, path.data(), length + 1);
                path.resize(length);
                paths.emplace_back(std::move(path));
            }
            DragFinish(drop);
            if (s->working) show_status(*s, L"请等待当前任务完成后再添加文件。");
            else scan(*s, std::move(paths));
            return 0;
        }
        case BeginMessage: {
            std::unique_ptr<std::vector<fs::path>> paths(reinterpret_cast<std::vector<fs::path>*>(lparam));
            scan(*s, std::move(*paths));
            return 0;
        }
        case ResultMessage: {
            std::unique_ptr<Event> event(reinterpret_cast<Event*>(lparam));
            receive(*s, *event);
            return 0;
        }
        case WM_CLOSE:
            if (s->working) {
                show_status(*s, L"请等待当前任务完成后再关闭。");
                return 0;
            }
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

extern "C" int run_desktop(const wchar_t* const* arguments, size_t count) {
    const HRESULT ole = OleInitialize(nullptr);
    const INITCOMMONCONTROLSEX common{sizeof(INITCOMMONCONTROLSEX), ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&common);
    int exit = 1;
    {
        State state;
        const auto module = GetModuleHandleW(nullptr);
        WNDCLASSEXW window{};
        window.cbSize = sizeof(window);
        window.lpfnWndProc = callback;
        window.hInstance = module;
        window.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        const auto icon = MAKEINTRESOURCEW(IDI_NCM_TOOL);
        window.hIcon = LoadIconW(module, icon);
        window.hIconSm = static_cast<HICON>(LoadImageW(module, icon, IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        window.hbrBackground = state.background;
        window.lpszClassName = WindowClass;
        RegisterClassExW(&window);
        const auto dpi = GetDpiForSystem();
        HWND handle = CreateWindowExW(0, WindowClass, L"NCM 转 MP3", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1040, dpi, 96), MulDiv(650, dpi, 96),
            nullptr, nullptr, module, &state);
        if (handle) {
            if (count) {
                auto paths = std::make_unique<std::vector<fs::path>>();
                for (size_t i = 0; i < count; ++i) paths->emplace_back(arguments[i]);
                if (PostMessageW(handle, BeginMessage, 0, reinterpret_cast<LPARAM>(paths.get()))) paths.release();
            }
            ShowWindow(handle, SW_SHOWNORMAL);
            UpdateWindow(handle);
            MSG msg{};
            int status;
            while ((status = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
                if (!IsDialogMessageW(handle, &msg)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            exit = status == 0 ? static_cast<int>(msg.wParam) : 1;
        }
        UnregisterClassW(WindowClass, module);
    }
    if (SUCCEEDED(ole)) OleUninitialize();
    return exit;
}
