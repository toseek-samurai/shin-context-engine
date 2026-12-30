#pragma once

// A second top-level surface shares only the D3D device with the dashboard.
// Input, font atlas, viewport, swap chain and presentation are independent.
constexpr UINT graph_message = WM_APP + 5;
HWND graph_panel = nullptr;
ComPtr<IDXGISwapChain> graph_swap;
ComPtr<ID3D11RenderTargetView> graph_target;
bool graph_renderable() {
    return graph_panel && IsWindowVisible(graph_panel) && !IsIconic(graph_panel);
}
void platform_show_graph(const std::string& id, const std::string& root, const std::string& name) {
    graph_window.open(id, root, name);
    PostMessageW(panel, graph_message, 0, 0);
}
void make_graph_target() {
    ComPtr<ID3D11Texture2D> buffer;
    checked(graph_swap->GetBuffer(0, IID_PPV_ARGS(&buffer)), "Cannot access the graph surface.");
    checked(device->CreateRenderTargetView(buffer.Get(), nullptr, &graph_target), "Cannot render the graph.");
}
void release_graph() {
    graph_window.close();
    if (graph_graphics.context) {
        {
            GraphGraphics::Scope use(graph_graphics);
            if (ImGui::GetIO().BackendRendererUserData) ImGui_ImplDX11_Shutdown();
            if (ImGui::GetIO().BackendPlatformUserData) ImGui_ImplWin32_Shutdown();
        }
        graph_graphics.destroy();
    }
    if (context) context->OMSetRenderTargets(0, nullptr, nullptr);
    graph_target.Reset();
    graph_swap.Reset();
    graph_panel = nullptr;
}
LRESULT CALLBACK graph_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_DESTROY) { release_graph(); return 0; }
    if (message == WM_CLOSE) { DestroyWindow(window); return 0; }
    try {
        if (message == WM_GETMINMAXINFO) {
            const int dpi = static_cast<int>(GetDpiForWindow(window));
            reinterpret_cast<MINMAXINFO*>(lparam)->ptMinTrackSize = {MulDiv(690, dpi, 96), MulDiv(510, dpi, 96)};
            return 0;
        }
        if (message == WM_DPICHANGED) {
            const auto* r = reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(window, nullptr, r->left, r->top, r->right-r->left, r->bottom-r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            graph_window.redraw = 3;
            return 0;
        }
        if (message == WM_SIZE && graph_swap && wparam != SIZE_MINIMIZED && LOWORD(lparam) && HIWORD(lparam)) {
            context->OMSetRenderTargets(0, nullptr, nullptr);
            graph_target.Reset();
            checked(graph_swap->ResizeBuffers(0, LOWORD(lparam), HIWORD(lparam), DXGI_FORMAT_UNKNOWN, 0),
                    "Cannot resize the graph surface.");
            make_graph_target();
        }
        if (message == WM_PAINT || message == WM_SIZE || message == WM_SETFOCUS || message == WM_KILLFOCUS ||
            (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) || (message >= WM_KEYFIRST && message <= WM_KEYLAST))
            graph_window.redraw = 3;
        if (graph_graphics.context) {
            GraphGraphics::Scope use(graph_graphics);
            shin_imgui_win32_scale(static_cast<float>(GetDpiForWindow(window)) / 96.f);
            if (ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam)) return 1;
            if (message == WM_KEYDOWN && wparam == VK_ESCAPE && !ImGui::GetIO().WantTextInput) {
                if (!graph_window.back()) PostMessageW(window, WM_CLOSE, 0, 0);
                return 0;
            }
        }
    } catch (const std::exception&) {
        PostMessageW(window, WM_CLOSE, 0, 0);
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

void show_graph_window() {
    if (!graph_window.live) return;
    const auto caption = wide(std::string(shin::ui::tr("Code graph")) + " — " + graph_window.name);
    if (!graph_panel) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = graph_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = desktop_icon;
        wc.lpszClassName = L"ShinCodeGraph";
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("Cannot register the graph window.");
        const auto dpi = static_cast<int>(GetDpiForWindow(panel));
        graph_panel = CreateWindowExW(0, wc.lpszClassName, caption.c_str(), WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(1140, dpi, 96), MulDiv(760, dpi, 96),
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!graph_panel) throw std::runtime_error("Cannot create the graph window.");
        try {
            const BOOL dark = TRUE;
            (void)DwmSetWindowAttribute(graph_panel, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
            ComPtr<IDXGIDevice> dxgi;
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory> factory;
            checked(device.As(&dxgi), "Cannot select the graph device.");
            checked(dxgi->GetAdapter(&adapter), "Cannot select the graph adapter.");
            checked(adapter->GetParent(IID_PPV_ARGS(&factory)), "Cannot select the graph renderer.");
            DXGI_SWAP_CHAIN_DESC desc{};
            desc.BufferCount = 2;
            desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.OutputWindow = graph_panel;
            desc.SampleDesc.Count = 1;
            desc.Windowed = TRUE;
            checked(factory->CreateSwapChain(device.Get(), &desc, &graph_swap), "Cannot allocate the graph surface.");
            make_graph_target();
            graph_graphics.create();
            GraphGraphics::Scope use(graph_graphics);
            const auto font = (known_folder(FOLDERID_Fonts) / "seguisym.ttf").string();
            ImFontConfig extra;
            extra.MergeMode = true;
            extra.DstFont = ImGui::GetIO().FontDefault;
            ImGui::GetIO().Fonts->AddFontFromFileTTF(font.c_str(), 14, &extra);
            if (!ImGui_ImplWin32_Init(graph_panel) || !ImGui_ImplDX11_Init(device.Get(), context.Get()))
                throw std::runtime_error("Cannot initialize the graph surface.");
        } catch (...) {
            DestroyWindow(graph_panel);
            throw;
        }
    }
    SetWindowTextW(graph_panel, caption.c_str());
    if (test_mode && !preview_mode) return;
    ShowWindow(graph_panel, IsIconic(graph_panel) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(graph_panel);
}

void draw_graph_window() {
    GraphGraphics::Scope use(graph_graphics);
    const float dpi = static_cast<float>(GetDpiForWindow(graph_panel)) / 96.f;
    shin_imgui_win32_scale(dpi);
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    auto& io = ImGui::GetIO();
    io.DisplaySize = {io.DisplaySize.x/dpi, io.DisplaySize.y/dpi};
    io.DisplayFramebufferScale = {dpi, dpi};
    ImGui::NewFrame();
    render_graph_window();
    ImGui::Render();
    constexpr float clear[]{background.x, background.y, background.z, 1};
    context->OMSetRenderTargets(1, graph_target.GetAddressOf(), nullptr);
    context->ClearRenderTargetView(graph_target.Get(), clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    if (!test_mode || preview_mode) checked(graph_swap->Present(0, 0), "Cannot present the graph.");
}
