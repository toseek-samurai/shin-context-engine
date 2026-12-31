#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <winhttp.h>
#include "shin/observer/local_updates.h"
#include "shin/windows/file.h"
#include "../ui/project_progress.h"
#include "../ui/client_connections.h"
#include "windows_installation.h"
#include "imgui_impl_win32.h"
#include "windows_dpi.h"
#include "windows_shell.h"
#include "imgui_impl_dx11.h"
#include "monitor_view.h"
#include <fstream>
#include <iostream>
#include <utility>
#include <future>
#include <cmath>
#include <limits>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT tray_message = WM_APP + 1;
constexpr UINT reopen_message = WM_APP + 2;
constexpr UINT language_message = WM_APP + 3;
constexpr UINT update_handoff_message = WM_APP + 4;
constexpr wchar_t window_class[] = L"ShinMonitorWindow";
HWND panel = nullptr, report = nullptr, report_edit = nullptr;
HFONT report_font = nullptr;
std::unique_ptr<Monitor> monitor;
std::unique_ptr<StateStore> preferences;
Json settings = Json::object();
ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext> context;
ComPtr<IDXGISwapChain> swap_chain;
ComPtr<ID3D11RenderTargetView> target;
ComPtr<ID3D11ShaderResourceView> brand_texture;
ImFont* symbols = nullptr;
NOTIFYICONDATAW tray{};
UINT taskbar_created = 0;
bool compact = false, modal = false, test_mode = false, preview_mode = false;
bool updates_page = false;
float test_dpi_scale = 1.0f;
void open_updates(bool check=true);
void check_about_updates();
bool management_page = false;
void open_management(int code);
void show_panel();
void refresh_quick_panel();
ViewState synthetic_view();
void render_management();

void checked(HRESULT result, const char* message) {
    if (FAILED(result)) throw std::runtime_error(message);
}
std::wstring wide(const std::string& value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (!count) throw std::runtime_error(shin::ui::tr("Invalid UTF-8 in Monitor input."));
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), count);
    return result;
}
fs::path known_folder(REFKNOWNFOLDERID id) {
    PWSTR value = nullptr;
    checked(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &value), shin::ui::tr("Cannot locate the user directory."));
    const fs::path path(value); CoTaskMemFree(value); return path;
}
void save_settings() {
    if (preferences) preferences->save(settings);
}
std::string platform_system_language() {
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN ? "ru" : "en";
}
bool platform_compact_view() { return compact; }
void platform_save_language(int preference) {
    settings["language"] = preference; save_settings();
    PostMessageW(panel, language_message, 0, 0);
}
void platform_save_view(int view) { settings["view"] = view; save_settings(); }
std::string platform_font() { return (known_folder(FOLDERID_Fonts) / "segoeui.ttf").string(); }
std::string platform_console_font() { return (known_folder(FOLDERID_Fonts) / "consola.ttf").string(); }
std::string platform_version() { return SHIN_OBSERVER_VERSION; }
bool platform_reduce_motion() {
    BOOL enabled = FALSE;
    return !SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) || !enabled;
}
void draw_brand(ImVec2 origin, float size) {
    if (brand_texture) ImGui::GetWindowDrawList()->AddImage(
        ImTextureRef(reinterpret_cast<ImTextureID>(brand_texture.Get())), origin, {origin.x + size, origin.y + size},
        {0, 0}, {1, 1}, ImGui::GetColorU32(sand));
}
bool platform_copy(const std::string& value) {
    const auto text = wide(value);
    const auto bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return false;
    void* buffer = GlobalLock(memory);
    if (!buffer) { GlobalFree(memory); return false; }
    memcpy(buffer, text.c_str(), bytes); GlobalUnlock(memory);
    if (!OpenClipboard(panel)) { GlobalFree(memory); return false; }
    const bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
    CloseClipboard();
    if (!ok) GlobalFree(memory);
    return ok;
}
void platform_reveal(const std::string& value) {
    const auto path = wide(value);
    PIDLIST_ABSOLUTE item = ILCreateFromPathW(path.c_str());
    if (item) { (void)SHOpenFolderAndSelectItems(item, 0, nullptr, 0); ILFree(item); }
}
UINT menu_choice(const std::vector<std::pair<UINT, std::wstring>>& items, UINT selected_id = 0) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return 0;
    for (const auto& [id, title] : items) AppendMenuW(menu, MF_STRING | (id == selected_id ? MF_CHECKED : 0), id, title.c_str());
    POINT point{}; GetCursorPos(&point);
    modal = true;
    SetForegroundWindow(panel);
    const UINT result = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        point.x, point.y, 0, panel, nullptr));
    modal = false; DestroyMenu(menu); PostMessageW(panel, WM_NULL, 0, 0);
    return result;
}
void show_report() {
    if (!report) {
        report = CreateWindowExW(WS_EX_TOOLWINDOW, L"ShinMonitorReport", wide(shin::ui::tr("Shin · Diagnostics")).c_str(),
            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 760, 640, panel, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!report) throw std::runtime_error(shin::ui::tr("Cannot open diagnostic report."));
    }
    SetWindowTextW(report_edit, wide(diagnostic_report_text + "\r\n\r\n" + diagnostic_copy).c_str());
    ShowWindow(report, SW_SHOW); SetForegroundWindow(report);
}
void platform_action(int code) {
    if (code == 80 || code == 83 || code == 84 || code == 85 || code == 116 || code == 112) { open_management(code); return; }
    if (code == check_updates) { check_about_updates(); return; }
    if (code == last_update_result || code == review_update) { open_updates(code == review_update); return; }
    if (code == 39) { show_report(); return; }
    if (code == compact_view) { compact = !compact; settings["compact"] = compact; save_settings(); show_panel(); return; }
    if (code == open_release_notes || code == open_repository || code == open_licenses ||
        code == open_exclusion_guide || code == open_homebrew_guide) {
        ShellExecuteW(panel, L"open", wide(monitor_link(code)).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    if (code == 43) {
        ComPtr<IFileOpenDialog> dialog;
        checked(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)), shin::ui::tr("Cannot open model history picker."));
        dialog->SetOptions(FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
        dialog->SetTitle(wide(shin::ui::tr("Shin numeric model history")).c_str());
        modal = true; const auto result = dialog->Show(panel); modal = false;
        if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
        checked(result, shin::ui::tr("Model history selection failed."));
        ComPtr<IShellItem> item; checked(dialog->GetResult(&item), shin::ui::tr("Cannot read selected file."));
        PWSTR raw = nullptr; checked(item->GetDisplayName(SIGDN_FILESYSPATH, &raw), shin::ui::tr("Cannot read file path."));
        const fs::path path(raw); CoTaskMemFree(raw);
        (void)read_model_usage(path, now_ms());
        monitor->set_usage_file(path); model_project.clear(); model_page = 0;
        settings["usage_file"] = path.string(); settings["model_project"] = ""; save_settings();
        return;
    }
    if (code == 40 && monitor) {
        const auto view = monitor->snapshot();
        const auto data = view.data.is_object() ? view.data : Json::object();
        const auto projects = data.value("telemetry", Json::object()).value("project_states", Json::array());
        const auto choices = shin::ui::model_project_choices(*view.usage, projects);
        std::vector<std::pair<UINT, std::wstring>> items;
        UINT chosen = 0, id = 100;
        for (const auto& row : choices) {
            items.emplace_back(id, wide(row.at("name").get<std::string>()));
            if (row.at("key") == model_project) chosen = id;
            ++id;
        }
        const auto choice = menu_choice(items, chosen);
        if (choice >= 100 && choice - 100 < choices.size()) {
            model_project = choices.at(choice - 100).at("key"); model_page = 0;
            settings["model_project"] = model_project; save_settings();
        }
        return;
    }
    UINT choice = 0;
    if (code == choose_language) {
        const auto choices = language_choices();
        choice = menu_choice({{113, wide(choices[0])}, {114, wide(choices[1])}, {115, wide(choices[2])}},
            static_cast<UINT>(113 + language_preference));
    } else if (code == 44) choice = menu_choice({{20,wide(shin::ui::tr("Now")).c_str()},{23,wide(shin::ui::tr("Last hour")).c_str()},{21,wide(shin::ui::tr("24 hours")).c_str()},{22,wide(shin::ui::tr("7 days")).c_str()}},
        history_hours == 0 ? 20 : history_hours == 1 ? 23 : history_hours == 24 ? 21 : 22);
    else if (code == 62) choice = menu_choice({{63,wide(shin::ui::tr("All queries")).c_str()},{64,wide(shin::ui::tr("Unclassified")).c_str()},{65,wide(shin::ui::tr("Diagnostic")).c_str()}}, static_cast<UINT>(63 + timing_filter));
    else if (code == 66) choice = menu_choice({{67,wide(shin::ui::tr("Recent requests in this run")).c_str()},{68,wide(shin::ui::tr("All retained history")).c_str()}}, timing_retained ? 68 : 67);
    if (choice) activate(static_cast<int>(choice));
}
void draw_icon(Icon icon, ImVec2 origin, float size, ImVec4 color) {
    // Windows' own MDL2 icon font, not a second hand-drawn icon set.
    constexpr auto glyphs = std::to_array<unsigned>({
        0xe73e,0xe72c,0xe823,0xe90f,0xe7ba,0xe769,0xeb55,0xe897,0xe81c,0xe8ab,0xe964,0xe8c8,0xe8b7,0xe76b,0xe9d9,0xe712,
        0xe713,0xe946,0xe774,0xe8e4,0xe7e8,0xeda2,0xe74d,0xe736,0xe943,0xe8a7,0xe76c,0xe70d,0xe896});
    static_assert(glyphs.size() == static_cast<std::size_t>(Icon::count));
    const unsigned cp = glyphs.at(static_cast<std::size_t>(icon));
    const char text[]{static_cast<char>(0xe0 | (cp >> 12)), static_cast<char>(0x80 | ((cp >> 6) & 63)), static_cast<char>(0x80 | (cp & 63)), 0};
    ImGui::GetWindowDrawList()->AddText(symbols, size, origin, ImGui::GetColorU32(color), text);
}
void load_brand() {
    ComPtr<IWICImagingFactory> factory;
    checked(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)), "Cannot load the Shin mark.");
    const auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(102), RT_RCDATA);
    if (!resource) throw std::runtime_error("Shin mark resource is missing.");
    const auto loaded = LoadResource(nullptr, resource);
    ComPtr<IWICStream> stream; checked(factory->CreateStream(&stream), "Cannot load mark stream.");
    checked(stream->InitializeFromMemory(static_cast<BYTE*>(LockResource(loaded)), SizeofResource(nullptr, resource)), "Cannot decode mark stream.");
    ComPtr<IWICBitmapDecoder> decoder; checked(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder), "Cannot decode mark.");
    ComPtr<IWICBitmapFrameDecode> frame; checked(decoder->GetFrame(0, &frame), "Cannot decode mark frame.");
    ComPtr<IWICBitmapScaler> scaler; checked(factory->CreateBitmapScaler(&scaler), "Cannot size mark.");
    checked(scaler->Initialize(frame.Get(), 64, 64, WICBitmapInterpolationModeFant), "Cannot resize mark.");
    ComPtr<IWICFormatConverter> converted; checked(factory->CreateFormatConverter(&converted), "Cannot convert mark.");
    checked(converted->Initialize(scaler.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom), "Cannot convert mark pixels.");
    std::array<BYTE, 64 * 64 * 4> pixels{};
    checked(converted->CopyPixels(nullptr, 64 * 4, static_cast<UINT>(pixels.size()), pixels.data()), "Cannot read mark pixels.");
    for (std::size_t i = 0; i < pixels.size(); i += 4) pixels[i] = pixels[i + 1] = pixels[i + 2] = 255;
    D3D11_TEXTURE2D_DESC description{};
    description.Width = description.Height = 64; description.MipLevels = description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM; description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_IMMUTABLE; description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA initial{pixels.data(), 64 * 4, 0};
    ComPtr<ID3D11Texture2D> texture;
    checked(device->CreateTexture2D(&description, &initial, &texture), "Cannot create mark texture.");
    checked(device->CreateShaderResourceView(texture.Get(), nullptr, &brand_texture), "Cannot display Shin mark.");
}
HICON logo() {
    ComPtr<IWICImagingFactory> factory;
    checked(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)), shin::ui::tr("Cannot load the Shin icon."));
    const auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(101), RT_RCDATA);
    if (!resource) throw std::runtime_error(shin::ui::tr("Shin icon resource is missing."));
    const auto loaded = LoadResource(nullptr, resource);
    ComPtr<IWICStream> stream; checked(factory->CreateStream(&stream), "Cannot load icon stream.");
    checked(stream->InitializeFromMemory(static_cast<BYTE*>(LockResource(loaded)), SizeofResource(nullptr, resource)), "Cannot decode icon stream.");
    ComPtr<IWICBitmapDecoder> decoder; checked(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder), "Cannot decode icon.");
    ComPtr<IWICBitmapFrameDecode> frame; checked(decoder->GetFrame(0, &frame), "Cannot decode icon frame.");
    ComPtr<IWICBitmapScaler> scaler; checked(factory->CreateBitmapScaler(&scaler), "Cannot size icon.");
    checked(scaler->Initialize(frame.Get(), 32, 32, WICBitmapInterpolationModeFant), "Cannot resize icon.");
    ComPtr<IWICFormatConverter> converted; checked(factory->CreateFormatConverter(&converted), "Cannot convert icon.");
    checked(converted->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom), "Cannot convert icon pixels.");
    std::array<BYTE,32*32*4> pixels{};
    checked(converted->CopyPixels(nullptr, 128, static_cast<UINT>(pixels.size()), pixels.data()), "Cannot read icon pixels.");
    DWORD light = 0, size = sizeof(light);
    (void)RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    for (std::size_t i=0;i<pixels.size();i+=4) pixels[i]=pixels[i+1]=pixels[i+2]=light ? 0 : pixels[i+3];
    BITMAPINFO info{}; info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth=32;
    info.bmiHeader.biHeight=-32; info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
    void* bits=nullptr; HBITMAP bitmap=CreateDIBSection(nullptr,&info,DIB_RGB_COLORS,&bits,nullptr,0);
    if (!bitmap) throw std::runtime_error("Cannot allocate tray icon.");
    memcpy(bits,pixels.data(),pixels.size());
    HBITMAP mask=CreateBitmap(32,32,1,1,nullptr);
    ICONINFO icon{TRUE,0,0,mask,bitmap}; const auto result=CreateIconIndirect(&icon);
    DeleteObject(mask); DeleteObject(bitmap);
    if (!result) throw std::runtime_error("Cannot create tray icon.");
    return result;
}
void register_icon() {
    if (test_mode && !preview_mode) return;
    tray.cbSize=sizeof(tray); tray.hWnd=panel; tray.uID=1;
    tray.uFlags=NIF_MESSAGE|NIF_ICON|NIF_TIP|NIF_SHOWTIP; tray.uCallbackMessage=tray_message;
    if (!tray.hIcon) tray.hIcon=logo();
    wcscpy_s(tray.szTip,L"Shin Monitor");
    if (!Shell_NotifyIconW(NIM_ADD,&tray)) return; // Explorer may be restarting; the timer retries.
    tray.uVersion=NOTIFYICON_VERSION_4; Shell_NotifyIconW(NIM_SETVERSION,&tray);
}
#include "windows_host.h"
#include "windows_command.h"
#include "windows_management.h"
#include "windows_updates.h"
#include "windows_graph.h"

float dashboard_height_limit(float dpi) {
    MONITORINFO info{sizeof(info)};
    if(!GetMonitorInfoW(MonitorFromWindow(panel,MONITOR_DEFAULTTONEAREST),&info)) return 0;
    const float available=static_cast<float>(info.rcWork.bottom-info.rcWork.top-24)/dpi;
    return std::max(1.0f,std::min(compact?560.0f:680.0f,available));
}
float render_frame(const ViewState& state,bool automatic=false,float test_height_limit=0) {
    poll_inline_disconnect();
    const float dpi = test_mode ? test_dpi_scale : static_cast<float>(GetDpiForWindow(panel))/96.0f;
    shin_imgui_win32_scale(dpi);
    ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame();
    auto& io = ImGui::GetIO(); io.DisplaySize = {io.DisplaySize.x/dpi,io.DisplaySize.y/dpi}; io.DisplayFramebufferScale = {dpi,dpi};
    ImGui::NewFrame();
    float preferred_height=0;
    if (management_page) render_management();
    else if (updates_page && release_check) render_windows_updates(release_check->snapshot());
    else {
        float height_limit=(test_mode&&automatic)?dashboard_height_limit(dpi):0;
        if(test_mode&&automatic&&test_height_limit>0) height_limit=std::min(height_limit,test_height_limit);
        preferred_height=render(state,height_limit);
        if (monitor) monitor->show_agent_access(dashboard_view == 1 && state.connected() ? diagnostic_root : std::string{});
    }
    ImGui::Render();
    constexpr float clear[]{background.x,background.y,background.z,1};
    context->OMSetRenderTargets(1,target.GetAddressOf(),nullptr); context->ClearRenderTargetView(target.Get(),clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    return preferred_height;
}
void make_target() {
    ComPtr<ID3D11Texture2D> back;
    checked(swap_chain->GetBuffer(0,IID_PPV_ARGS(&back)),"Cannot get Monitor render buffer.");
    checked(device->CreateRenderTargetView(back.Get(),nullptr,&target),"Cannot create Monitor render target.");
}
LRESULT CALLBACK report_proc(HWND window,UINT message,WPARAM wparam,LPARAM lparam) {
    if(message==WM_CREATE) {
        report_edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",L"",WS_CHILD|WS_VISIBLE|WS_VSCROLL|ES_MULTILINE|ES_READONLY|ES_AUTOVSCROLL,
            0,0,1,1,window,nullptr,GetModuleHandleW(nullptr),nullptr);
        const auto dpi=GetDpiForWindow(window);
        report_font=CreateFontW(-MulDiv(17,static_cast<int>(dpi?dpi:96),96),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,
            DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_NATURAL_QUALITY,DEFAULT_PITCH,L"Segoe UI");
        SendMessageW(report_edit,WM_SETFONT,reinterpret_cast<WPARAM>(report_font?report_font:GetStockObject(DEFAULT_GUI_FONT)),TRUE); return 0;
    }
    if(message==WM_SIZE) { MoveWindow(report_edit,0,0,LOWORD(lparam),HIWORD(lparam),TRUE);return 0; }
    if(message==WM_CLOSE) { ShowWindow(window,SW_HIDE);return 0; }
    if(message==WM_DESTROY) {if(report_font)DeleteObject(report_font);report_font=nullptr;report_edit=nullptr;report=nullptr;return 0;}
    return DefWindowProcW(window,message,wparam,lparam);
}
LRESULT CALLBACK window_proc(HWND window,UINT message,WPARAM wparam,LPARAM lparam) {
    if (message == language_message) {
        if (report) SetWindowTextW(report, wide(shin::ui::tr("Shin · Diagnostics")).c_str());
        refresh_quick_panel();
        return 0;
    }
    try {
        if (message == graph_message) { show_graph_window(); return 0; }
        shin_imgui_win32_scale(test_mode?test_dpi_scale:static_cast<float>(GetDpiForWindow(window))/96.0f);
        if(ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(window,message,wparam,lparam)) return 1;
        if(taskbar_created && message==taskbar_created) { register_icon();return 0; }
        switch(message) {
        case WM_ERASEBKGND: {
            RECT client{}; GetClientRect(window,&client);
            const auto dc=reinterpret_cast<HDC>(wparam);
            const auto previous=SetDCBrushColor(dc,RGB(static_cast<BYTE>(background.x*255),static_cast<BYTE>(background.y*255),static_cast<BYTE>(background.z*255)));
            FillRect(dc,&client,reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            SetDCBrushColor(dc,previous); return 1;
        }
        case update_handoff_message:
            // A failed preference write must not keep the installation waiting.
            try { capture_desktop_placement(true); } catch (const std::exception&) {}
            DestroyWindow(window);
            return 0;
        case reopen_message: show_panel(); return 0;
        case WM_SIZE:
            if(swap_chain && wparam!=SIZE_MINIMIZED) {
                context->OMSetRenderTargets(0,nullptr,nullptr); target.Reset();
                checked(swap_chain->ResizeBuffers(0,LOWORD(lparam),HIWORD(lparam),DXGI_FORMAT_UNKNOWN,0),"Cannot resize Monitor."); make_target();
            }
            capture_desktop_placement(false); update_monitor_visibility(); return 0;
        case WM_EXITSIZEMOVE: capture_desktop_placement(true); return 0;
        case WM_GETMINMAXINFO: {
            const auto dpi = static_cast<int>(GetDpiForWindow(window));
            auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
            MONITORINFO info{sizeof(info)}; GetMonitorInfoW(MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST),&info);
            limits->ptMinTrackSize = {std::min(MulDiv(480,dpi,96),static_cast<int>(info.rcWork.right-info.rcWork.left)),
                std::min(MulDiv(360,dpi,96),static_cast<int>(info.rcWork.bottom-info.rcWork.top))};
            return 0;
        }
        case WM_DPICHANGED: {
            const auto* rect = reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window,nullptr,rect->left,rect->top,rect->right-rect->left,rect->bottom-rect->top,SWP_NOZORDER|SWP_NOACTIVATE); return 0;
        }
        // Let DefWindowProc perform normal activation and keyboard-focus work.
        // Only the independent quick popup dismisses on focus loss.
        case WM_ACTIVATE: break;
        case WM_KEYDOWN:
            if(wparam==VK_ESCAPE && !modal) {
                if(management_page || updates_page) management_page=updates_page=false;
                else if (!back_from_panel_page()) activate(32);
                return 0;
            }
            if(wparam=='W' && (GetKeyState(VK_CONTROL)&0x8000)) {close_panel();return 0;}
            break;
        case WM_CLOSE: close_panel(); return 0;
        case WM_QUERYENDSESSION: return TRUE;
        case WM_ENDSESSION: if(wparam) capture_desktop_placement(true); return 0;
        case WM_DESTROY: close_quick_panel(); PostQuitMessage(0);return 0;
        case WM_SETTINGCHANGE:
            if(!test_mode) {
                const auto next=logo(), previous=tray.hIcon;
                tray.hIcon=next;Shell_NotifyIconW(NIM_MODIFY,&tray);
                if(previous) DestroyIcon(previous);
            } return 0;
        case WM_TIMER:
            if(wparam==1 && monitor && !test_mode) {
                const auto state=monitor->snapshot();
                wcscpy_s(tray.szTip, wide(shin::ui::tr(state.connection.updating() ? "Shin: updating status" :
                    state.connected() ? "Shin: service connected" : "Shin: no fresh service response")).c_str());
                if(!Shell_NotifyIconW(NIM_MODIFY,&tray)) register_icon();
                if(IsWindowVisible(quick_popup)) refresh_quick_panel();
            } return 0;
        case tray_message:
            if(LOWORD(lparam)==NIN_SELECT || LOWORD(lparam)==NIN_KEYSELECT) {
                if(IsWindowVisible(quick_popup)) close_quick_panel();else show_quick_panel();
            } else if(LOWORD(lparam)==WM_LBUTTONDBLCLK) {
                show_panel();
            } else if(LOWORD(lparam)==WM_CONTEXTMENU) {
                close_quick_panel();
                const auto choice=menu_choice({{1,wide(shin::ui::tr("Open Monitor")).c_str()},{5,wide(shin::ui::tr("About Shin")).c_str()},{4,wide(shin::ui::tr("Check for updates…")).c_str()},{2,wide(shin::ui::tr("Compact view")).c_str()},{3,wide(shin::ui::tr("Quit Monitor")).c_str()}},compact?2:0);
                if(choice==1) show_panel();
                else if(choice==2) {compact=!compact;settings["compact"]=compact;save_settings();if(IsWindowVisible(window))show_panel();}
                else if(choice==3) {capture_desktop_placement(true);DestroyWindow(window);}
                else if(choice==4) open_updates();
                else if(choice==5) { management_page=updates_page=false; activate(about); show_panel(); }
            } return 0;
        default: break;
        }
    } catch(const std::exception& error) {
        MessageBoxW(window,wide(error.what()).c_str(),L"Shin Monitor",MB_OK|MB_ICONWARNING);
    }
    return DefWindowProcW(window,message,wparam,lparam);
}

void save_frame(const fs::path& path, IDXGISwapChain* surface = nullptr) {
    ComPtr<ID3D11Texture2D> source; checked((surface ? surface : swap_chain.Get())->GetBuffer(0,IID_PPV_ARGS(&source)),"Cannot read frame.");
    D3D11_TEXTURE2D_DESC description{};source->GetDesc(&description);
    description.Usage=D3D11_USAGE_STAGING;description.BindFlags=0;description.CPUAccessFlags=D3D11_CPU_ACCESS_READ;description.MiscFlags=0;
    ComPtr<ID3D11Texture2D> copy;checked(device->CreateTexture2D(&description,nullptr,&copy),"Cannot stage frame.");
    context->CopyResource(copy.Get(),source.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};checked(context->Map(copy.Get(),0,D3D11_MAP_READ,0,&mapped),"Cannot map frame.");
    struct Unmap { ID3D11DeviceContext* context; ID3D11Resource* resource; ~Unmap(){context->Unmap(resource,0);} } unmap{context.Get(),copy.Get()};
    std::size_t bright=0, ink_pixels=0;
    for(UINT y=0;y<description.Height;++y) for(UINT x=0;x<description.Width;++x) {
        const auto* p=static_cast<BYTE*>(mapped.pData)+y*mapped.RowPitch+x*4;
        if(p[0]>110||p[1]>110||p[2]>110) ++bright;
        if(p[0]<190 && p[1]<190 && p[2]<190) ++ink_pixels;
    }
    if(bright<400 || ink_pixels<400) throw std::runtime_error("Blank Monitor render: "+path.filename().string()+
        " bright="+std::to_string(bright)+" ink="+std::to_string(ink_pixels));
    ComPtr<IWICImagingFactory> factory;checked(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory)),"Cannot encode frame.");
    ComPtr<IWICStream> stream;checked(factory->CreateStream(&stream),"Cannot create PNG stream.");
    checked(stream->InitializeFromFilename(path.c_str(),GENERIC_WRITE),"Cannot open PNG output.");
    ComPtr<IWICBitmapEncoder> encoder;checked(factory->CreateEncoder(GUID_ContainerFormatPng,nullptr,&encoder),"Cannot create PNG encoder.");
    checked(encoder->Initialize(stream.Get(),WICBitmapEncoderNoCache),"Cannot initialize PNG.");
    ComPtr<IWICBitmapFrameEncode> frame;checked(encoder->CreateNewFrame(&frame,nullptr),"Cannot create PNG frame.");
    checked(frame->Initialize(nullptr),"Cannot initialize PNG frame.");checked(frame->SetSize(description.Width,description.Height),"Cannot size PNG frame.");
    WICPixelFormatGUID format=GUID_WICPixelFormat32bppRGBA;checked(frame->SetPixelFormat(&format),"Cannot set PNG pixels.");
    ComPtr<IWICBitmap> bitmap;
    checked(factory->CreateBitmapFromMemory(description.Width,description.Height,GUID_WICPixelFormat32bppRGBA,
        mapped.RowPitch,mapped.RowPitch*description.Height,static_cast<BYTE*>(mapped.pData),&bitmap),"Cannot map PNG source pixels.");
    ComPtr<IWICBitmapSource> encoded;
    checked(WICConvertBitmapSource(format,bitmap.Get(),&encoded),"Cannot convert negotiated PNG format.");
    checked(frame->WriteSource(encoded.Get(),nullptr),"Cannot write PNG pixels.");
    checked(frame->Commit(),"Cannot commit PNG frame.");checked(encoder->Commit(),"Cannot commit PNG.");
}
void check_action_bounds(ImVec2 size) {
    for(const auto& action:ui_actions)
        if(action.origin.x < -1 || action.origin.y < -1 || action.origin.x+action.size.x>size.x+1 || action.origin.y+action.size.y>size.y+1)
            throw std::runtime_error("Monitor action exceeds viewport: " + action.label + " view=" + std::to_string(dashboard_view) +
                " viewport=" + std::to_string(size.x) + "x" + std::to_string(size.y) +
                " box=" + std::to_string(action.origin.x) + "," + std::to_string(action.origin.y) +
                "," + std::to_string(action.size.x) + "," + std::to_string(action.size.y));
}

void check_action_ids() {
    std::set<ImGuiID> seen;
    for (const auto& action : ui_actions) {
        if (action.item_id && !seen.insert(action.item_id).second)
            throw std::runtime_error("Monitor has conflicting ImGui IDs: " + action.label);
    }
    if (seen.empty()) throw std::runtime_error("Monitor actions did not expose their actual ImGui IDs.");
}

std::set<int> reachable_panel_actions(const ViewState& state, ImVec2 size,bool automatic=false) {
    std::set<int> reachable;
    const auto collect = [&] {
        check_action_bounds(size);check_action_ids();
        for(const auto& action:ui_actions) if(action.enabled && !action.informational) reachable.insert(action.chart);
    };
    SendMessageW(panel,WM_SETFOCUS,0,0);
    SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(static_cast<int>(size.x/2),static_cast<int>(size.y/2)));
    collect();
    for(int frame=0;frame<9;++frame) {
        SendMessageW(panel,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<SHORT>(-2*WHEEL_DELTA)),0);
        render_frame(state,automatic);collect();
    }
    for(int frame=0;frame<3;++frame) {
        SendMessageW(panel,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<SHORT>(20*WHEEL_DELTA)),0);
        render_frame(state,automatic);collect();
    }
    return reachable;
}

unsigned documentation_warning_render(ViewState state, const fs::path& output, ImVec2 size) {
    state.connection.received(Clock::now());
    state.data["telemetry"]["project_states"][0]["documentation_warnings"]=2;
    const auto previous_language=shin::ui::language();
    unsigned frames=0;
    for(const auto language:{shin::ui::Language::en,shin::ui::Language::ru}) for(bool details:{false,true}) {
        shin::ui::set_language(language);
        dashboard_view=1;selected=details?"shin":"";
        for(int frame=0;frame<3;++frame) render_frame(state);
        check_action_bounds(size);
        check_action_ids();
        const std::string title=shin::ui::tr("Ready with documentation warnings");
        const std::string links=std::string(shin::ui::tr("Broken documentation links: "))+"2";
        const auto visible=std::find_if(ui_actions.begin(),ui_actions.end(),[&](const auto& action) {
            return details ? action.chart==55 && action.label.starts_with(links) :
                action.chart==-1 && action.label.find(title)!=std::string::npos;
        });
        if(visible==ui_actions.end()) throw std::runtime_error("Documentation warning is not visible in Monitor.");
        if(details && (Json::parse(diagnostic_copy).at("documentation_warnings")!=2 ||
            diagnostic_report_text.find(links)==std::string::npos))
            throw std::runtime_error("Monitor report lost the documentation warning count.");
        const auto name=std::string("docs-")+(language==shin::ui::Language::ru?"ru-":"en-")+
            std::to_string(static_cast<int>(size.x))+"x"+std::to_string(static_cast<int>(size.y))+(details?"-details.png":"-list.png");
        save_frame(output/name);++frames;
    }
    shin::ui::set_language(previous_language);selected.clear();
    return frames;
}

unsigned updates_render(const fs::path& output, ImVec2 size) {
    const auto previous_language = shin::ui::language();
    unsigned frames = 0;
    for (const auto language : {shin::ui::Language::en, shin::ui::Language::ru}) {
        shin::ui::set_language(language);
        for (const auto phase : {WindowsUpdateState::idle, WindowsUpdateState::checking, WindowsUpdateState::current,
                WindowsUpdateState::offer, WindowsUpdateState::failed}) {
            const WindowsUpdateSnapshot state{phase, {{"version", "2.0.5-dev.999"}}};
            windows_update_details_open=false;
            const auto paint = [&] {
                ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
                render_windows_updates(state); ImGui::Render();
                constexpr float clear[]{background.x,background.y,background.z,1};
                context->OMSetRenderTargets(1,target.GetAddressOf(),nullptr); context->ClearRenderTargetView(target.Get(),clear);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            };
            for (int frame = 0; frame < 3; ++frame) paint();
            check_action_bounds(size); check_action_ids();
            const auto find = [](int id) { return std::find_if(ui_actions.begin(), ui_actions.end(), [=](const auto& action) { return action.chart == id; }); };
            if (find(201) == ui_actions.end()) throw std::runtime_error("Updates has no visible return action.");
            if (size.y >= 440) {
                if (find(205) == ui_actions.end() || find(205)->enabled == (phase == WindowsUpdateState::checking))
                    throw std::runtime_error("Update check is hidden or incorrectly enabled.");
                if (phase == WindowsUpdateState::offer && (find(202) == ui_actions.end() || find(204) == ui_actions.end() || find(209) == ui_actions.end()))
                    throw std::runtime_error("Reviewed Windows download actions are hidden.");
                if (find(203) != ui_actions.end()) throw std::runtime_error("Technical checksum action leaked into the default update view.");
                if (phase != WindowsUpdateState::offer && find(202) != ui_actions.end())
                    throw std::runtime_error("Unreviewed MSI download is visible.");
            }
            save_frame(output/(std::string("updates-")+(language==shin::ui::Language::ru?"ru-":"en-")+
                std::to_string(static_cast<int>(size.x))+"x"+std::to_string(static_cast<int>(size.y))+"-"+std::to_string(static_cast<int>(phase))+".png"));
            ++frames;
            if(phase==WindowsUpdateState::offer && size.y>=440) {
                windows_update_details_open=true;
                // Move into this newly displayed child as a user would. An
                // unchanged pointer can retain ImGui's previous wheel owner.
                SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(2,2));
                for(int frame=0;frame<3;++frame) paint();
                SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(static_cast<int>(size.x/2),static_cast<int>(size.y/2)));
                for(int attempt=0;attempt<8;++attempt) {
                    if(attempt) SendMessageW(panel,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<SHORT>(-3*WHEEL_DELTA)),0);
                    for(int frame=0;frame<3;++frame) paint();
                    if(find(203)!=ui_actions.end()) break;
                }
                if(find(203)==ui_actions.end()) {
                    save_frame(output/"unreachable-update-details.png");
                    const auto mouse=ImGui::GetIO().MousePos;
                    throw std::runtime_error("Expanded checksum action cannot be reached by scrolling: "+
                        std::to_string(static_cast<int>(size.x))+"x"+std::to_string(static_cast<int>(size.y))+
                        " mouse="+std::to_string(mouse.x)+","+std::to_string(mouse.y));
                }
                check_action_bounds(size);check_action_ids();
                save_frame(output/(std::string("updates-details-")+(language==shin::ui::Language::ru?"ru-":"en-")+
                    std::to_string(static_cast<int>(size.x))+"x"+std::to_string(static_cast<int>(size.y))+".png"));
                ++frames;
                windows_update_details_open=false;
                SendMessageW(panel,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<SHORT>(20*WHEEL_DELTA)),0);
                for(int frame=0;frame<3;++frame) paint();
            }
        }
        run_windows_update_action([] {throw Error("unsafe-directory","Synthetic launch refusal");});
        const WindowsUpdateSnapshot retry{WindowsUpdateState::offer,{{"available",true},{"version","2.0.5-dev.999"}}};
        for(int frame=0;frame<3;++frame) {
            ImGui_ImplDX11_NewFrame();ImGui_ImplWin32_NewFrame();ImGui::NewFrame();
            render_windows_updates(retry);ImGui::Render();
            constexpr float clear[]{background.x,background.y,background.z,1};
            context->OMSetRenderTargets(1,target.GetAddressOf(),nullptr);context->ClearRenderTargetView(target.Get(),clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        check_action_bounds(size);check_action_ids();
        if(!IsWindow(panel) || windows_update_launch_error!="unsafe-directory")
            throw std::runtime_error("Update launch failure closed Monitor or lost the offer.");
        if(size.y>=600 && std::none_of(ui_actions.begin(),ui_actions.end(),[](const auto& action){return action.chart==202 && action.enabled;}))
            throw std::runtime_error("Update launch refusal disabled the next explicit attempt.");
        if(size.y>=440 && std::none_of(ui_actions.begin(),ui_actions.end(),[](const auto& action){return action.chart==208;}))
            throw std::runtime_error("Update launch failure has no visible diagnostic action.");
        save_frame(output/(std::string("update-launch-error-")+(language==shin::ui::Language::ru?"ru-":"en-")+
            std::to_string(static_cast<int>(size.x))+"x"+std::to_string(static_cast<int>(size.y))+".png"));
        ++frames;windows_update_launch_error.clear();
        windows_setup_status={{"phase","review-required"},{"ok",false},
            {"error",{{"code","installation-project-not-ready"}}},
            {"projects",Json::array({{{"root","C:/Synthetic/Project"},{"ok",false},{"error_code","profile-policy-revision-conflict"}}})}};
        const auto paint_setup_result = [&] {
            for(int frame=0;frame<3;++frame) {
                ImGui_ImplDX11_NewFrame();ImGui_ImplWin32_NewFrame();ImGui::NewFrame();
                render_windows_updates(retry);ImGui::Render();
                constexpr float clear[]{background.x,background.y,background.z,1};
                context->OMSetRenderTargets(1,target.GetAddressOf(),nullptr);context->ClearRenderTargetView(target.Get(),clear);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            }
        };
        paint_setup_result();
        check_action_bounds(size);check_action_ids();
        if(size.y>=600 && std::none_of(ui_actions.begin(),ui_actions.end(),[](const auto& action){return action.chart==202 && action.enabled;}))
            throw std::runtime_error("A finished project preparation failure blocked the next update.");
        if(size.y>=440) {
            SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(2,2));
            paint_setup_result();
            SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(static_cast<int>(size.x/2),static_cast<int>(size.y/2)));
            const auto available = [](int id) {
                return std::any_of(ui_actions.begin(),ui_actions.end(),[=](const auto& action){return action.chart==id && action.enabled;});
            };
            for(int attempt=0;attempt<8 && !available(207);++attempt) {
                SendMessageW(panel,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<SHORT>(-3*WHEEL_DELTA)),0);
                paint_setup_result();
            }
            if(!available(206) || !available(207))
                throw std::runtime_error("Project preparation report and retry could not be reached by scrolling.");
            check_action_bounds(size);check_action_ids();
        }
        save_frame(output/(std::string("setup-result-")+(language==shin::ui::Language::ru?"ru-":"en-")+
            std::to_string(static_cast<int>(size.x))+"x"+std::to_string(static_cast<int>(size.y))+".png"));
        ++frames;windows_setup_status=Json::object();
        SendMessageW(panel,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<SHORT>(20*WHEEL_DELTA)),0);
        paint_setup_result();
    }
    shin::ui::set_language(previous_language);
    return frames;
}

void check_update_worker() {
    std::promise<void> release;
    const auto gate = release.get_future().share();
    std::atomic<int> calls{0};
    WindowsReleaseCheck check([&] { ++calls; gate.wait(); return Json{{"ok", true}, {"available", true}, {"version", "2.0.5-dev.999"}}; });
    const auto await_result = [](WindowsReleaseCheck& checker) {
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (checker.snapshot().state == WindowsUpdateState::checking && Clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return checker.snapshot();
    };
    check.check();
    const bool pending = check.snapshot().state == WindowsUpdateState::checking;
    check.check(); // A second click must not queue another network operation.
    release.set_value();
    const auto offer = await_result(check);
    if (!pending || calls != 1 || offer.state != WindowsUpdateState::offer || offer.offer.value("version", "") != "2.0.5-dev.999")
        throw std::runtime_error("Windows update worker lost its pending or reviewed state.");
    present_windows_check(offer);
    if (release_update_version != "2.0.5-dev.999") throw std::runtime_error("Missing About offer.");
    WindowsReleaseCheck current([] { return Json{{"ok", true}, {"available", false}}; });
    current.check();
    if (await_result(current).state != WindowsUpdateState::current) throw std::runtime_error("Windows update worker lost current state.");
    present_windows_check(current.snapshot());
    if (release_check_state != ReleaseCheck::current || !release_update_version.empty()) throw std::runtime_error("Stale About offer.");
    WindowsReleaseCheck failed([]() -> Json { throw Error("update-check-failed", "Synthetic offline response."); });
    failed.check();
    if (await_result(failed).state != WindowsUpdateState::failed) throw std::runtime_error("Windows update worker lost failure state.");
    present_windows_check(failed.snapshot());
    if (release_check_state != ReleaseCheck::failed) throw std::runtime_error("Missing About retry.");
    release_check_state=ReleaseCheck::idle;
}

unsigned check_update_launch_errors() {
    unsigned calls=0;
    run_windows_update_action([&] {++calls;throw Error("unsafe-directory","Synthetic refusal");});
    if(calls!=1 || windows_update_launch_error!="unsafe-directory")
        throw std::runtime_error("Typed update launch refusal escaped or lost its code.");
    run_windows_update_action([&] {++calls;throw std::runtime_error("Synthetic native failure");});
    if(calls!=2 || windows_update_launch_error!="update-helper-launch-failed")
        throw std::runtime_error("Native update launch failure escaped its action boundary.");
    run_windows_update_action([&] {++calls;});
    if(calls!=3 || !windows_update_launch_error.empty() || !IsWindow(panel))
        throw std::runtime_error("Update launch retry did not recover in the same Monitor.");
    return calls;
}

void management_and_dpi_test(const fs::path& output,const ViewState& state) {
    for(float scale:{1.0f,1.5f,2.0f}) {
        test_dpi_scale=scale;dashboard_view=0;management_page=false;updates_page=false;
        SetWindowPos(panel,nullptr,0,0,static_cast<int>(520*scale),static_cast<int>(680*scale),SWP_NOZORDER|SWP_NOACTIVATE);
        for(int frame=0;frame<3;++frame) render_frame(state);
        check_action_bounds({520,680});
        const auto click = [&](int code) {
            const auto item=std::find_if(ui_actions.begin(),ui_actions.end(),[code](const auto& action){
                return action.chart==code && action.enabled && !action.informational;
            });
            if(item==ui_actions.end()) throw std::runtime_error("Missing DPI action: "+std::to_string(code));
            const auto x=static_cast<int>((item->origin.x+item->size.x/2)*scale);
            const auto y=static_cast<int>((item->origin.y+item->size.y/2)*scale);
            SendMessageW(panel,WM_SETFOCUS,0,0);SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(x,y));
            SendMessageW(panel,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(x,y));
            for(int frame=0;frame<2;++frame) render_frame(state);
            SendMessageW(panel,WM_LBUTTONUP,0,MAKELPARAM(x,y));
            for(int frame=0;frame<3;++frame) render_frame(state);
        };
        click(13);
        if(dashboard_view!=3) throw std::runtime_error("DPI physical click did not activate Settings.");
        save_frame(output/("dpi-"+std::to_string(static_cast<int>(scale*100))+".png"));
        click(history_settings);
        if(settings_view!=SettingsPage::history) throw std::runtime_error("History row did not open its page.");
        click(back_to_settings);
        if(settings_view!=SettingsPage::overview) throw std::runtime_error("History lost its parent page.");
        click(about);
        release_check=std::make_unique<WindowsReleaseCheck>([] { return Json{{"ok",true},{"available",false}}; });
        click(check_updates);
        if(dashboard_view!=4 || updates_page || release_check->snapshot().state==WindowsUpdateState::idle)
            throw std::runtime_error("Check did not start inline in About.");
        release_check.reset();
        release_check_state=ReleaseCheck::idle;
        click(back_from_utility);
        if(dashboard_view!=0) throw std::runtime_error("About lost the original page.");
    }
    test_dpi_scale=1;
    const auto language=shin::ui::language();management.root="C:\\Projects\\Synthetic";
    management.agents={{{{"client","codex"},{"label","Codex"},{"config","C:\\Users\\Example\\.codex\\config.toml"},{"detected",true}},false,Json()}};
    for(const auto selected_language:{shin::ui::Language::en,shin::ui::Language::ru}) {
        shin::ui::set_language(selected_language);
        for(const auto size:{ImVec2{620,720},ImVec2{620,660},ImVec2{400,560},ImVec2{360,440},ImVec2{280,240}}) {
            SetWindowPos(panel,nullptr,0,0,static_cast<int>(size.x),static_cast<int>(size.y),SWP_NOZORDER|SWP_NOACTIVATE);
            for(const auto page:{WindowsManagement::Page::setup,WindowsManagement::Page::storage,WindowsManagement::Page::project,WindowsManagement::Page::login}) {
                management.page=page;management_page=true;
                management.storage={{"ok",true},{"used_bytes",1048576},{"quota_bytes",1073741824},{"reclaimable_bytes",524288},{"revision","synthetic"}};
                for(int frame=0;frame<3;++frame) render_frame(state);
                check_action_bounds(size);check_action_ids();
                save_frame(output/("management-"+std::to_string(static_cast<int>(page))+"-"+std::to_string(static_cast<int>(size.x))+"-"+(selected_language==shin::ui::Language::ru?"ru":"en")+".png"));
            }
        }
    }
    management_page=false;management.root.clear();shin::ui::set_language(language);dashboard_view=0;
}

void desktop_size_test(const fs::path& output,const ViewState& state) {
    const auto previous_language=shin::ui::language();
    const auto foreground=GetForegroundWindow();
    const bool visible=IsWindowVisible(panel)!=FALSE;
    unsigned cases=0;
    for(float scale:{1.0f,1.5f,2.0f}) for(bool compact_size:{false,true}) {
        test_dpi_scale=scale;compact=compact_size;
        for(const auto language:{shin::ui::Language::en,shin::ui::Language::ru}) for(const int view:{0,1,3,2,4}) {
            shin::ui::set_language(language);dashboard_view=view;selected.clear();monitor_motion=MonitorMotion{};
            const int width=static_cast<int>((compact_size?480:720)*scale),height=static_cast<int>(560*scale);
            SetWindowPos(panel,nullptr,0,0,width,height,SWP_NOZORDER|SWP_NOACTIVATE);
            RECT before{};GetWindowRect(panel,&before);
            for(int frame=0;frame<3;++frame) {
                render_frame(state);checked(swap_chain->Present(0,0),"Cannot present desktop layout frame.");
            }
            RECT after{};GetWindowRect(panel,&after);
            if(!EqualRect(&before,&after) || GetForegroundWindow()!=foreground || (IsWindowVisible(panel)!=FALSE)!=visible)
                throw std::runtime_error("Desktop content changed the user's size, position, visibility or focus.");
            check_action_bounds({static_cast<float>(width)/scale,static_cast<float>(height)/scale});check_action_ids();++cases;
        }
    }
    test_dpi_scale=1;compact=false;shin::ui::set_language(previous_language);dashboard_view=0;
    std::ofstream(output/"desktop-size-result.json")<<Json{{"cases",cases},{"user_size_preserved",true},{"focus_preserved",true}}.dump(2);
}

void documentation_main_views(ViewState state,const fs::path& output) {
    const auto previous_language=shin::ui::language();
    const int previous_preference=language_preference;
    state.connection.received(Clock::now());
    auto& telemetry=state.data["telemetry"];
    const auto base_project=telemetry["project_states"][0];
    telemetry["project_states"]=Json::array();
    const std::array names{"Atlas","Ledger","Beacon"};
    const std::array ids{"shin","ledger","beacon"};
    for(std::size_t i=0;i<names.size();++i) {
        auto project=base_project;
        project.update({{"id",ids[i]},{"name",names[i]},{"root",std::string("C:\\Projects\\")+names[i]},
            {"activity_age_ms",120000+i*60000},{"last_check_age_ms",14000},{"last_success_age_ms",14000}});
        telemetry["project_states"].push_back(project);
    }
    state.agent_access_root=telemetry["project_states"].front().at("root").get<std::string>();
    state.agent_access=std::make_shared<Json>(Json::array({
        {{"label","Codex"},{"access_state","configured"}},
        {{"label","Claude Code"},{"access_state","not-configured"}}
    }));
    auto& history=telemetry["history"];
    constexpr std::int64_t captured=1792756800000;
    history["captured_at_ms"]=captured;history["oldest_at_ms"]=captured-3600000;
    history["minute_timeline"]=Json::array();history["rows"]=14000;
    history["projects"]=Json::array({{{"id","shin"},{"requests",120},{"errors",0},{"unobserved",0}},
        {{"id","ledger"},{"requests",41},{"errors",0},{"unobserved",0}},
        {{"id","beacon"},{"requests",25},{"errors",0},{"unobserved",0}}});
    auto searches=Json::array();
    double total_ms=0;
    for(int minute=0;minute<=60;++minute) {
        const double rss=(174+minute*.7+(minute>35?17:0)+(minute%7<3?2:0))*1048576;
        const bool missing=minute>=24 && minute<=27;
        const double latency=26+(minute%9)*1.4+(minute==36?24:0);
        if(minute>=36 && minute<60) {
            searches.push_back(Json::array({captured-(60-minute)*60000,latency,false}));
            total_ms+=latency;
        }
        if(minute==60) telemetry["samples"]=Json::array({{{"elapsed_ms",3600000},{"rss_bytes",rss},{"workers",0}}});
        history["minute_timeline"].push_back(Json::array({captured-(60-minute)*60000,
            3+(minute<60 && minute%20==0?1:0),0,0,latency*10,10,
            missing?Json(nullptr):Json(rss),missing?Json(nullptr):Json(rss),missing?0:30,1,
            minute<45?"run-a":"run-b"}));
    }
    history["project_searches"]=Json::array({{{"id","shin"},{"searches",searches.size()},{"errors",0},
        {"diagnostic",0},{"mean_ms",total_ms/searches.size()},{"recent",std::move(searches)}}});
    history["project_searches_truncated"]=false;
    struct Capture { int view; const char* name; const char* project=""; bool offer=false; };
    const Capture views[]{{0,"overview"},{1,"projects"},{1,"project-analytics","shin"},
        {3,"settings"},{4,"about"},{4,"update","",true}};
    settings_view=SettingsPage::overview;
    last_installation=ReceiptStatus::installed;
    for(const auto language:{shin::ui::Language::en,shin::ui::Language::ru}) {
        apply_language_preference(language==shin::ui::Language::ru?2:1);history_hours=1;selected.clear();project_page=0;
        for(const auto& [view,name,project,offer]:views) {
            dashboard_view=view;monitor_motion=MonitorMotion{};
            selected=project;
            release_update_version=offer?"2.0.5-dev.999":"";
            SetWindowPos(panel,nullptr,0,0,520,680,SWP_NOZORDER|SWP_NOACTIVATE);
            // Give charts the full desktop layout and fit shorter pages to their content.
            // Keep the same sizing mode from the settling frames through capture.
            const auto height=view==0 || !selected.empty() ? 580 : static_cast<int>(render_frame(state,true));
            SetWindowPos(panel,nullptr,0,0,520,height,SWP_NOZORDER|SWP_NOACTIVATE);
            SendMessageW(panel,WM_MOUSEMOVE,0,MAKELPARAM(-100,-100));
            for(int frame=0;frame<8;++frame) {
                render_frame(state);
                checked(swap_chain->Present(0,0),"Cannot present documentation frame.");
            }
            RECT client{};GetClientRect(panel,&client);
            const ImVec2 size{static_cast<float>(client.right),static_cast<float>(client.bottom)};
            render_frame(state);
            if(view==0 || view==1) {
                const auto counted=std::string(shin::ui::tr("Projects"))+" (3)";
                const auto tab=std::find_if(ui_actions.begin(),ui_actions.end(),[](const auto& a){return a.chart==11;});
                if(tab==ui_actions.end() || tab->label!=counted || !tab->enabled || tab->informational)
                    throw std::runtime_error("The Projects tab lost its count or action.");
                if(view==0 && std::any_of(ui_actions.begin(),ui_actions.end(),[](const auto& a) {
                    return a.chart==121 || a.chart==180 || !a.project.empty();
                })) throw std::runtime_error("Overview repeated project controls.");
            }
            if(view==3 || view==4) {
                const auto actions=reachable_panel_actions(state,size);
                if(view==4 && (actions.contains(review_update)!=offer || actions.contains(check_updates)==offer))
                    throw std::runtime_error("About did not switch from checking to reviewing the offer.");
            }
            check_action_bounds(size);check_action_ids();
            save_frame(output/(std::string("monitor-")+name+(language==shin::ui::Language::ru?"-ru.png":"-en.png")));
        }
    }
    release_update_version.clear();
    apply_language_preference(previous_preference);shin::ui::set_language(previous_language);selected.clear();dashboard_view=0;
}

ViewState synthetic_view() {
    ViewState state;
    const Json project{{"id","shin"},{"name","Shin Context Engine"},{"root","C:\\Projects\\Shin"},
        {"phase","current"},{"active_issue",false},{"error_code",""},{"publications",12},{"preparations",12},{"last_tick_ms",42},{"authority","local"},{"query_ready",true}};
    state.data={{"version",SHIN_OBSERVER_VERSION},{"core_version",SHIN_VERSION},{"registry_error",""},{"enrollment_errors",Json::object()},
        {"query_workers",0},{"telemetry",{{"project_states",Json::array({project})},{"history",{{"status","ready"}}}}}};
    state.connection.received(Clock::now());
    return state;
}

#include "graph_fixture_test.h"
void graph_render_test(const fs::path& output) {
    const auto* primary = ImGui::GetCurrentContext();
    for (const auto* scenario : {"code-map", "code-nested", "code-graph", "code-tour"}) {
        graph_render_fixture(scenario);
        show_graph_window();
        if (!graph_panel || graph_panel == panel || !graph_graphics.context || graph_graphics.context == primary)
            throw std::runtime_error("Graph surface is not independent.");
        for (int i = 0; i < 4 || (graph_graphics.motion.active && i < 120); ++i) {
            if (i == 1 && std::string_view(scenario) == "code-tour") graph_pause_fixture();
            draw_graph_window();
            if (graph_graphics.motion.active) Sleep(10);
        }
        if (graph_graphics.motion.active) throw std::runtime_error("Graph animation did not settle.");
        save_frame(output / (std::string(scenario) + ".png"), graph_swap.Get());
        if (std::string_view(scenario) == "code-tour") {
            graph_check_fixture([] {
                SendMessageW(graph_panel, WM_KEYDOWN, VK_ESCAPE, 1);
                SendMessageW(graph_panel, WM_KEYUP, VK_ESCAPE, 1);
            });
            graph_check_observation();
        }
        if (ImGui::GetCurrentContext() != primary) throw std::runtime_error("Graph switched desktop context.");
        SendMessageW(graph_panel, WM_CLOSE, 0, 0);
        if (graph_panel || graph_graphics.context || graph_window.live || !IsWindow(panel))
            throw std::runtime_error("Graph did not close independently.");
    }
}

int render_test(const fs::path& output, bool shell) {
    fs::create_directories(output);
    graph_render_test(output);
    check_update_worker();
    const auto launch_attempts=check_update_launch_errors();
    auto state=synthetic_view();
    unsigned frames=0;
    unsigned cold_frames=0;
    unsigned documentation_frames=0;
    unsigned update_frames=0;
    const std::pair<int,int> views[]{{0,0},{1,0},{2,0},{2,1},{2,2},{3,0},{4,0}};
    for(const auto size: {ImVec2{520,680},ImVec2{620,810},ImVec2{400,560},ImVec2{448,620},ImVec2{432,460},ImVec2{360,440},ImVec2{280,340},ImVec2{280,240}}) {
        SetWindowPos(panel,nullptr,0,0,static_cast<int>(size.x),static_cast<int>(size.y),SWP_NOZORDER|SWP_NOACTIVATE);
        // No successful reply has ever arrived: different from a disconnected
        // monitor that still holds its last good snapshot.
        for(const auto [view,activity]:views) {
            dashboard_view=view; activity_view=activity; timing_open=view==2 && activity==0;
            ViewState cold;
            cold.connection.failed("service-unavailable");
            for(int frame=0;frame<3;++frame) render_frame(cold);
            save_frame(output/("cold-"+std::to_string(++cold_frames)+".png"));
        }
        for(const auto [view,activity]:views) for(bool online:{false,true}) {
            dashboard_view=view; activity_view=activity; timing_open=view==2 && activity==0;
            state.connection.received(Clock::now());
            if (!online) for (int failure = 0; failure < 3; ++failure) state.connection.failed("service-disconnected");
            for(int frame=0;frame<3;++frame) render_frame(state);
            check_action_bounds(size);
            check_action_ids();
            if(view==3) {
                const auto reachable=reachable_panel_actions(state,size);
                for(const int id:std::array<int,6>{83,112,choose_language,compact_view,history_settings,back_from_utility}) if(!reachable.contains(id))
                    throw std::runtime_error("Settings action is unreachable: "+std::to_string(id));
                if(reachable.contains(check_updates) || reachable.contains(review_update) || reachable.contains(last_update_result))
                    throw std::runtime_error("Settings duplicated About update actions.");
            } else if(view==4) {
                const auto reachable=reachable_panel_actions(state,size);
                for(const int id:{check_updates,last_update_result,copy_version_details,open_release_notes,open_repository,open_licenses,back_from_utility})
                    if(!reachable.contains(id)) throw std::runtime_error("About action is unreachable: "+std::to_string(id));
            }
            save_frame(output/(std::to_string(++frames)+".png"));
        }
        documentation_frames+=documentation_warning_render(state,output,size);
        dashboard_view=1; selected="shin";
        for(int frame=0;frame<3;++frame) render_frame(state);
        check_action_ids(); check_action_bounds(size); selected.clear();
        update_frames+=updates_render(output,size);
    }
    management_and_dpi_test(output,state);
    desktop_size_test(output,state);
    documentation_main_views(state,output);
    const auto icon=logo();DestroyIcon(icon);
    {
        struct Restore { ~Restore(){test_mode=true;} } restore;
        test_mode=false;
        if(shell) {
            taskbar_created=RegisterWindowMessageW(L"TaskbarCreated");
            register_icon();
            if(!Shell_NotifyIconW(NIM_MODIFY,&tray)) throw std::runtime_error("Notification icon was not registered.");
            Shell_NotifyIconW(NIM_DELETE,&tray);
            SendMessageW(panel,taskbar_created,0,0);
            if(!Shell_NotifyIconW(NIM_MODIFY,&tray)) throw std::runtime_error("Notification icon was not restored after TaskbarCreated.");
            Shell_NotifyIconW(NIM_DELETE,&tray);
        }
        ShowWindow(panel,SW_SHOWNOACTIVATE);SendMessageW(panel,WM_ACTIVATE,WA_INACTIVE,0);
        if(!IsWindowVisible(panel)) throw std::runtime_error("Desktop dismissed on focus loss.");
        ShowWindow(panel,SW_SHOWNOACTIVATE);SendMessageW(panel,WM_KEYDOWN,VK_ESCAPE,0);
        if(!IsWindowVisible(panel)) throw std::runtime_error("Desktop dismissed on Escape.");
        SendMessageW(panel,WM_CLOSE,0,0);
        if(IsWindowVisible(panel) || !IsWindow(panel)) throw std::runtime_error("Desktop close did not hide the live host.");
    }
    std::ofstream(output/"result.json")<<Json{{"frames",frames},{"cold_frames",cold_frames},{"documentation_frames",documentation_frames},{"update_frames",update_frames},
        {"dpi_scales",Json::array({100,150,200})},{"dpi_physical_clicks",true},{"management_en_ru",true},
        {"unique_action_ids",true},{"update_controls",true},{"update_worker",true},{"update_launch_attempts",launch_attempts},
        {"nonblank",true},{"action_bounds",true},{"logo",true},
        {"shell_integration",shell},{"taskbar_recreated_event",shell ? Json(true) : Json(nullptr)},
        {"desktop_focus_preserved",true},{"desktop_escape_preserved",true},{"close_to_tray",true}}.dump(2);
    return 0;
}
#include "windows_host_test.h"
}

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR,int) {
    const HRESULT com=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    int exit_code=1;
    try {
        checked(com,shin::ui::tr("Cannot initialize Windows desktop components."));
        int argc=0;auto argv=CommandLineToArgvW(GetCommandLineW(),&argc);
        if(!argv) throw std::runtime_error(shin::ui::tr("Cannot read Monitor arguments."));
        std::vector<std::wstring> args(argv,argv+argc);LocalFree(argv);
        if(args.size()==3 && args[1]==L"--update-preflight-test") {
            test_mode=true;
            const auto prefix=current_executable_path().parent_path().parent_path();
            windows_update::verify_registered_msi_installation(prefix);
            const auto folder=fs::absolute(fs::path(args[2])).lexically_normal();
            auto result=windows_update::stage_update_helper(prefix,folder);
            result.update({{"ok",true},{"msi_root_verified",true},{"version",SHIN_OBSERVER_VERSION}});
            {StateStore preflight_state(folder,true);preflight_state.recover_pending();preflight_state.save(result);}
            CoUninitialize();return 0;
        }
        if(args.size()==3 && args[1]==L"--update-check-test") {
            test_mode=true;
            std::ofstream(fs::path(args[2])) << fetch_windows_release().dump(2);
            CoUninitialize(); return 0;
        }
        fs::path home=known_folder(FOLDERID_Profile)/".shin-ce", output;
        std::wstring caption=L"Shin Monitor test";
        bool test_shell=true, shell_mode=false, background_start=false;
        if(args.size()==3 && (args[1]==L"--render-test" || args[1]==L"--render-headless-test")) {
            test_mode=true;output=args[2];test_shell=args[1]==L"--render-test";
        }
        else if(args.size()==3 && args[1]==L"--window-shell-test") { test_mode=true;shell_mode=true;output=args[2]; }
        else if(args.size()==3 && args[1]==L"--desktop-preview") { test_mode=true;preview_mode=true;output=args[2]; }
        else if(args.size()==2 && args[1]==L"--background") background_start=true;
        else if(args.size()==3 && args[1]==L"--home") home=args[2];
        else if(args.size()!=1) throw std::runtime_error(shin::ui::tr("Use shin-tray [--home DIRECTORY]."));
        if(!test_mode || preview_mode || shell_mode) {
            if(!test_mode) if(const auto installed=installed_local_home(current_executable_path())) {
                if(args.size()==3 && args[1]==L"--home" && fs::absolute(home)!=*installed) throw std::runtime_error(shin::ui::tr("Monitor belongs to another installed home."));
                home=*installed;
            }
            if(test_mode) {output=fs::absolute(output).lexically_normal();fs::create_directories(output);home=output/"synthetic-home";}
            home=fs::absolute(home).lexically_normal();
            caption=L"Shin Monitor "+wide(digest(home.string()).substr(0,24));
            const auto base=test_mode?output:known_folder(FOLDERID_LocalAppData)/"Shin";
            if(!test_mode) ensure_private_directory(base);
            const auto folder=base/("monitor-"+digest(home.string()).substr(0,24));ensure_private_directory(folder);
            try { preferences=std::make_unique<StateStore>(folder,true); }
            catch(const Error& error) {
                if(error.code=="writer-busy") {
                    if(shell_mode) throw Error("window-shell-fixture-busy","Window shell qualification output is already in use.");
                    if(activate_existing_monitor(caption,background_start)) {
                        if(test_mode) std::cout<<Json{{"ok",true},{"existing_instance",true}}.dump()<<'\n';
                        CoUninitialize();return 0;
                    }
                }
                throw;
            }
            preferences->recover_pending();
            settings=preferences->load().value_or(Json::object());
            apply_language_preference(settings.value("language",0));
            dashboard_view=std::clamp(settings.value("view",0),0,3);compact=settings.value("compact",false);
            model_project=settings.value("model_project","");
            if(!test_mode) {
                management.home=home;
                monitor=std::make_unique<Monitor>(home,fs::path(settings.value("usage_file","")),
                    ClientSettingsLocation{current_executable_path().parent_path()/"shin-ce.exe", known_folder(FOLDERID_Profile)});
            }
        }
        // Render in logical coordinates into a physical-resolution framebuffer.
        // Mouse coordinates use the same DPI transform; no DWM bitmap scaling.
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        INITCOMMONCONTROLSEX controls{sizeof(controls),ICC_STANDARD_CLASSES};
        if(!InitCommonControlsEx(&controls)) throw std::runtime_error("Cannot initialize Windows controls.");
        WNDCLASSEXW wc{sizeof(wc)};wc.lpfnWndProc=window_proc;wc.hInstance=instance;wc.lpszClassName=window_class;wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);
        desktop_icon=logo();wc.hIcon=desktop_icon;wc.hIconSm=desktop_icon;
        if(!RegisterClassExW(&wc)) throw std::runtime_error(shin::ui::tr("Cannot register Monitor window."));
        wc.lpfnWndProc=report_proc;wc.lpszClassName=L"ShinMonitorReport";RegisterClassExW(&wc);
        const bool render_fixture=test_mode && !shell_mode && !preview_mode;
        panel=CreateWindowExW(render_fixture?WS_EX_TOOLWINDOW:shin::tray::windows_shell::desktop_extended_style,
            window_class,preview_mode?L"Shin Monitor · Windows preview":L"Shin Monitor",
            render_fixture?WS_POPUP:shin::tray::windows_shell::desktop_style,0,0,720,760,nullptr,nullptr,instance,nullptr);
        if(!panel) throw std::runtime_error(shin::ui::tr("Cannot create Monitor window."));
        // Opt into the documented system dark frame when available. Older
        // Windows versions keep their standard frame if the attribute is absent.
        const BOOL dark_frame=TRUE;
        (void)DwmSetWindowAttribute(panel,DWMWA_USE_IMMERSIVE_DARK_MODE,&dark_frame,sizeof(dark_frame));
        DXGI_SWAP_CHAIN_DESC desc{};desc.BufferCount=2;desc.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.OutputWindow=panel;desc.SampleDesc.Count=1;desc.Windowed=TRUE;desc.SwapEffect=DXGI_SWAP_EFFECT_DISCARD;
        const auto driver=test_mode?D3D_DRIVER_TYPE_WARP:D3D_DRIVER_TYPE_HARDWARE;
        auto result=D3D11CreateDeviceAndSwapChain(nullptr,driver,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&swap_chain,&device,nullptr,&context);
        if(FAILED(result) && !test_mode) result=D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&desc,&swap_chain,&device,nullptr,&context);
        checked(result,shin::ui::tr("Direct3D 11 is unavailable."));make_target();load_brand();
        configure_imgui();
        const auto symbol_path=(known_folder(FOLDERID_Fonts)/"seguisym.ttf").string();
        ImFontConfig fallback;fallback.MergeMode=true;fallback.DstFont=ImGui::GetIO().FontDefault;
        ImGui::GetIO().Fonts->AddFontFromFileTTF(symbol_path.c_str(),14,&fallback);
        if(console_font!=ImGui::GetIO().FontDefault) {
            ImFontConfig console_fallback;console_fallback.MergeMode=true;console_fallback.DstFont=console_font;
            ImGui::GetIO().Fonts->AddFontFromFileTTF(symbol_path.c_str(),13,&console_fallback);
        }
        symbols=ImGui::GetIO().Fonts->AddFontFromFileTTF((known_folder(FOLDERID_Fonts)/"segmdl2.ttf").string().c_str(),14);
        if(!symbols) throw std::runtime_error(shin::ui::tr("Windows icon font is unavailable."));
        ImGui_ImplWin32_Init(panel);ImGui_ImplDX11_Init(device.Get(),context.Get());
        if(!render_fixture) initialize_quick_panel(instance,caption);
        if(preview_mode) release_check=std::make_unique<WindowsReleaseCheck>([] {return Json{{"ok",true},{"available",false}};});
        if(test_mode && !preview_mode) exit_code=shell_mode?window_shell_test(output):render_test(output,test_shell);
        else {
            taskbar_created=RegisterWindowMessageW(L"TaskbarCreated");register_icon();SetTimer(panel,1,2000,nullptr);
            present_monitor_start(background_start);
            MSG message{};bool running=true;
            while(running) {
                while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) {
                    if(message.message==WM_QUIT) {running=false;break;}
                    if(route_quick_keyboard(message)) continue;
                    TranslateMessage(&message);DispatchMessageW(&message);
                }
                if(!running) break;
                if(!preview_mode) {
                    poll_windows_installation();
                    if(windows_update_waits_for_monitor()) { SendMessageW(panel,update_handoff_message,0,0); continue; }
                }
                static auto update_due=Clock::now()+std::chrono::seconds(5);
                if(!preview_mode && settings.value("automatic_update_checks",true) && Clock::now()>=update_due) {
                    if(!release_check) release_check=std::make_unique<WindowsReleaseCheck>();
                    release_check->check();update_due=Clock::now()+std::chrono::hours(6);
                }
                if (release_check) present_windows_check(release_check->snapshot());
                last_installation = windows_receipt_status(windows_update_result);
                if(desktop_renderable()) {
                    render_frame(preview_mode?synthetic_view():monitor->snapshot());
                    checked(swap_chain->Present(1,0),shin::ui::tr("Monitor graphics device was lost."));
                }
                if (graph_renderable() && monitor && graph_window.frame(*monitor)) draw_graph_window();
                const DWORD panel_wait = desktop_renderable() ? (monitor_motion.active ? 16 : 50) : INFINITE;
                const DWORD graph_wait = graph_renderable() ? (graph_graphics.motion.active ? 16 :
                    (graph_window.redraw || code_graph.pending ? 40 : 800)) : INFINITE;
                MsgWaitForMultipleObjectsEx(0,nullptr,std::min(panel_wait,graph_wait),QS_ALLINPUT,MWMO_INPUTAVAILABLE);
            }
            exit_code=0;
        }
        if (graph_panel) DestroyWindow(graph_panel);
        ImGui_ImplDX11_Shutdown();ImGui_ImplWin32_Shutdown();ImGui::DestroyContext();
    } catch(const std::exception& error) {
        if(test_mode) {
            const auto* typed=dynamic_cast<const Error*>(&error);
            std::cerr<<Json{{"ok",false},{"error",typed?error_json(*typed):Json{{"code","window-test-failed"},{"message",error.what()}}}}.dump()<<'\n';
        }
        else MessageBoxW(nullptr,wide(error.what()).c_str(),L"Shin Monitor",MB_OK|MB_ICONERROR);
    }
    if (graph_panel) DestroyWindow(graph_panel);
    if(tray.hIcon) {Shell_NotifyIconW(NIM_DELETE,&tray);DestroyIcon(tray.hIcon);}
    release_check.reset();monitor.reset();preferences.reset();
    if(report) DestroyWindow(report);
    if(quick_popup) DestroyWindow(quick_popup);
    if(quick_font) DeleteObject(quick_font);
    if(quick_heading_font) DeleteObject(quick_heading_font);
    if(quick_brush) DeleteObject(quick_brush);
    if(desktop_icon) DestroyIcon(desktop_icon);
    target.Reset();swap_chain.Reset();context.Reset();device.Reset();
    if(panel && IsWindow(panel)) DestroyWindow(panel);
    if(SUCCEEDED(com)) CoUninitialize();
    return exit_code;
}
