// StartGlassTap.dll
// Injected into StartMenuExperienceHost.exe through XAML Diagnostics (TAP).
// Adjusts the fullscreen Start background stack (image / overlay) and tile plate opacities.

#include "framework.h"

#include <string>
#include <utility>
#include <memory>

using namespace winrt;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::UI;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Media;
using namespace winrt::Windows::UI::Xaml::Controls;
namespace Shapes = winrt::Windows::UI::Xaml::Shapes;

namespace {

constexpr GUID kTapClsid = { 0x7a0d4e2c, 0x9b3f, 0x4d61, { 0x8e, 0x52, 0x3f, 0x1c, 0x6a, 0x9b, 0x0d, 0x77 } };
const wchar_t* const kConfigFileName = L"startglass-config.dat";
const wchar_t* const kBgFileName = L"startglass-bg.img";
constexpr DWORD kConfigMagic = 0x534C4753; // 'SGLS'

struct RuntimeConfig
{
    DWORD magic;
    DWORD overlay;
    DWORD tile;
    DWORD group;
};

bool ReadRuntimeConfig(RuntimeConfig& config)
{
    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring path = std::wstring(tempDir) + kConfigFileName;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD read = 0;
    BOOL ok = ReadFile(file, &config, sizeof(config), &read, nullptr);
    CloseHandle(file);
    return ok && read == sizeof(config) && config.magic == kConfigMagic;
}

// The Start host runs inside an AppContainer and cannot read HKCU\Software\StartGlass
// (RegGetValueW fails with ERROR_ACCESS_DENIED), so the loader mirrors the settings
// into a small binary file in the host's package temp folder.
DWORD ReadDword(const wchar_t* name, DWORD fallback)
{
    RuntimeConfig config = {};
    if (!ReadRuntimeConfig(config))
        return fallback;
    DWORD value = fallback;
    if (wcscmp(name, L"BackgroundOpacity") == 0)
        value = config.overlay;
    else if (wcscmp(name, L"TileOpacity") == 0)
        value = config.tile;
    else if (wcscmp(name, L"GroupPlateOpacity") == 0)
        value = config.group;
    return value;
}

DWORD ClampPercent(DWORD value)
{
    return value > 100 ? 100 : value;
}

class GlassWatcher : public implements<GlassWatcher, IVisualTreeServiceCallback2, non_agile>
{
public:
    explicit GlassWatcher(com_ptr<IXamlDiagnostics> diag) : m_diag(std::move(diag)) {}

    static com_ptr<GlassWatcher> Start(com_ptr<IXamlDiagnostics> diag)
    {
        auto watcher = make_self<GlassWatcher>(std::move(diag));
        // Keep the callback alive for the lifetime of the host process.
        watcher->m_keepAlive = watcher;
        HANDLE thread = CreateThread(nullptr, 0, &GlassWatcher::AdviseThread, watcher.get(), 0, nullptr);
        if (thread)
            CloseHandle(thread);
        return watcher;
    }

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation, VisualElement element, VisualMutationType mutationType) noexcept override
    {
        if (mutationType != Add)
            return S_OK;

        try
        {
            const std::wstring_view type{ element.Type, SysStringLen(element.Type) };
            const std::wstring_view name{ element.Name, SysStringLen(element.Name) };

            if (name == L"FallbackFullBleedBackground")
            {
                ApplyBackgroundImage(element);
            }
            else if (name == L"FullBleedBackground")
            {
                Border layer = FromHandle<Border>(element.Handle);
                layer.Background(SolidColorBrush(Colors::Transparent()));
                layer.Opacity(0);
            }
            else if (name == L"BackgroundColorOverlay")
            {
                Border layer = FromHandle<Border>(element.Handle);
                layer.Opacity(double(ClampPercent(ReadDword(L"BackgroundOpacity", 0))) / 100.0);
            }
            else if (type == L"Windows.UI.Xaml.Shapes.Rectangle" && name == L"BackgroundElement")
            {
                // Left navigation pane (48x824) and strip backgrounds: always fully transparent so they
                // show the background image instead of a gray tint, independent of the tile opacity.
                ApplyOpacityValue(element, 0.0);
            }
            else if (type == L"Windows.UI.Xaml.Shapes.Rectangle" && name == L"Background")
            {
                ApplyRectangleOpacity(element, L"TileOpacity");
            }
            else if (name == L"EdpGroupPlate")
            {
                ApplyRectangleOpacity(element, L"GroupPlateOpacity");
            }
            else if (name == L"BackgroundElement" && type == L"Windows.UI.Xaml.Controls.Border")
            {
                // Navigation pane acrylic background; hide its tint so it does not turn gray.
                Border pane = FromHandle<Border>(element.Handle);
                auto background = pane.Background();
                if (auto acrylic = background.try_as<AcrylicBrush>())
                {
                    acrylic.TintOpacity(0);
                    acrylic.TintLuminosityOpacity(IReference<double>(0.0));
                }
                else
                {
                    pane.Background(SolidColorBrush(Colors::Transparent()));
                }
            }
        }
        catch (...)
        {
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) noexcept override
    {
        return S_OK;
    }

private:
    static DWORD WINAPI AdviseThread(LPVOID param)
    {
        auto self = static_cast<GlassWatcher*>(param);
        try
        {
            auto service = self->m_diag.as<IVisualTreeService3>();
            service->AdviseVisualTreeChange(self);
        }
        catch (...)
        {
        }
        return 0;
    }

    template <typename T>
    T FromHandle(InstanceHandle handle) const
    {
        IInspectable object{ nullptr };
        check_hresult(m_diag->GetIInspectableFromHandle(handle, reinterpret_cast<::IInspectable**>(put_abi(object))));
        return object.as<T>();
    }

    struct ImageFitState
    {
        double pixelWidth = 0;
        double pixelHeight = 0;
    };

    void ApplyBackgroundImage(const VisualElement& element)
    {
        Border layer = FromHandle<Border>(element.Handle);

        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        std::wstring imagePath = std::wstring(tempDir) + kBgFileName;

        if (GetFileAttributesW(imagePath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            // No custom image configured: make the background transparent.
            layer.Background(SolidColorBrush(Colors::Transparent()));
            layer.Opacity(0);
            return;
        }

        // The Start host is an AppContainer process: ms-appdata URIs fail with E_NETWORK_ERROR,
        // an absolute file:/// URI pointing into its own temp folder works.
        std::wstring uri = L"file:///" + imagePath;
        for (auto& ch : uri)
        {
            if (ch == L'\\')
                ch = L'/';
        }

        Imaging::BitmapImage bitmap;
        bitmap.UriSource(Uri(uri));

        Canvas canvas;
        Image image;
        image.Stretch(Stretch::Fill);
        image.HorizontalAlignment(HorizontalAlignment::Left);
        image.VerticalAlignment(VerticalAlignment::Top);
        image.Source(bitmap);
        canvas.Children().Append(image);

        layer.Background(SolidColorBrush(Colors::Transparent()));
        layer.Child(canvas);
        layer.Opacity(1);

        auto state = std::make_shared<ImageFitState>();
        auto apply = [layer, image, canvas, state]()
        {
            const double w = layer.ActualWidth();
            const double h = layer.ActualHeight();
            const double iw = state->pixelWidth;
            const double ih = state->pixelHeight;
            const int screenW = GetSystemMetrics(SM_CXSCREEN);
            const int screenH = GetSystemMetrics(SM_CYSCREEN);
            if (iw <= 0 || ih <= 0 || w <= 0 || h <= 0 || screenW <= 0 || screenH <= 0)
                return;

            // Replicate the desktop "Fill" layout over the full screen (uniform scale, centered),
            // then show the part of that image visible above the taskbar.
            const double fullHeight = double(screenH) * w / double(screenW);
            const double byWidth = w / iw;
            const double byHeight = fullHeight / ih;
            const double scale = byWidth > byHeight ? byWidth : byHeight;
            const double dispW = scale * iw;
            const double dispH = scale * ih;
            const double offX = (w - dispW) / 2.0;
            const double offY = -(dispH - fullHeight) / 3.0;

            image.Width(dispW);
            image.Height(dispH);
            Canvas::SetLeft(image, offX);
            Canvas::SetTop(image, offY);
            RectangleGeometry clip;
            clip.Rect(Rect(0, 0, w, h));
            canvas.Clip(clip);
        };

        bitmap.ImageOpened([state, apply](IInspectable const& sender, RoutedEventArgs const&)
        {
            try
            {
                auto bmp = sender.as<Imaging::BitmapImage>();
                state->pixelWidth = bmp.PixelWidth();
                state->pixelHeight = bmp.PixelHeight();
                apply();
            }
            catch (...)
            {
            }
        });
        layer.Loaded([apply](IInspectable const&, RoutedEventArgs const&) { apply(); });
        layer.SizeChanged([apply](IInspectable const&, SizeChangedEventArgs const&) { apply(); });
    }

    void ApplyRectangleOpacity(const VisualElement& element, const wchar_t* valueName)
    {
        ApplyOpacityValue(element, double(ClampPercent(ReadDword(valueName, 100))) / 100.0);
    }

    void ApplyOpacityValue(const VisualElement& element, double target)
    {
        Shapes::Rectangle rect = FromHandle<Shapes::Rectangle>(element.Handle);
        rect.Opacity(target);

        // Tile templates apply their visual state after the element is added; re-apply on Loaded
        // and whenever something else changes Opacity back.
        rect.Loaded([target](IInspectable const& sender, RoutedEventArgs const&)
        {
            try
            {
                sender.as<Shapes::Rectangle>().Opacity(target);
            }
            catch (...)
            {
            }
        });
        rect.RegisterPropertyChangedCallback(UIElement::OpacityProperty(), [target](DependencyObject const& sender, DependencyProperty const&)
        {
            try
            {
                auto rect = sender.as<Shapes::Rectangle>();
                const double current = rect.Opacity();
                const double diff = current - target;
                if (diff > 0.001 || diff < -0.001)
                    rect.Opacity(target);
            }
            catch (...)
            {
            }
        });
    }

    com_ptr<IXamlDiagnostics> m_diag;
    com_ptr<GlassWatcher> m_keepAlive;
};

class GlassTap : public implements<GlassTap, IObjectWithSite>
{
public:
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* site) noexcept override
    {
        m_site.copy_from(site);
        if (!m_site)
            return S_OK;
        try
        {
            auto diag = m_site.as<IXamlDiagnostics>();
            GlassWatcher::Start(std::move(diag));
        }
        catch (...)
        {
            return winrt::to_hresult();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** site) noexcept override
    {
        if (!site)
            return E_POINTER;
        *site = nullptr;
        if (!m_site)
            return E_FAIL;
        return m_site->QueryInterface(riid, site);
    }

private:
    com_ptr<IUnknown> m_site;
};

class GlassTapFactory : public implements<GlassTapFactory, IClassFactory>
{
public:
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** object) noexcept override
    {
        if (!object)
            return E_POINTER;
        *object = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        try
        {
            return make<GlassTap>().as(riid, object);
        }
        catch (...)
        {
            return winrt::to_hresult();
        }
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL) noexcept override
    {
        return S_OK;
    }
};

} // namespace

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* object)
{
    if (!object)
        return E_POINTER;
    *object = nullptr;
    if (clsid != kTapClsid)
        return CLASS_E_CLASSNOTAVAILABLE;
    try
    {
        return make<GlassTapFactory>().as(riid, object);
    }
    catch (...)
    {
        return winrt::to_hresult();
    }
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow()
{
    return get_module_lock() ? S_FALSE : S_OK;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
