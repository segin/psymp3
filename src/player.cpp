/*
 * player.cpp - class implementation for player class
 * This file is part of PsyMP3.
 * Copyright © 2011-2026 Kirn Gill <segin2005@gmail.com>
 *
 * PsyMP3 is free software. You may redistribute and/or modify it under
 * the terms of the ISC License <https://opensource.org/licenses/ISC>
 *
 * Permission to use, copy, modify, and/or distribute this software for
 * any purpose with or without fee is hereby granted, provided that
 * the above copyright notice and this permission notice appear in all
 * copies.
 * 
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 * DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA
 * OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include "psymp3.h"

std::atomic<bool> Player::guiRunning{false};
std::atomic<bool> Player::dialogOpen{false};
std::atomic<Uint32> Player::s_app_loop_interval_ms{33}; // 33ms ~= 30 FPS default
std::atomic<bool> Player::s_unlimited_fps{false};
std::atomic<Uint32> Player::s_last_gui_iteration_tick{0};

namespace {

bool widgetBelongsToWindow(const Widget* candidate, const WindowFrameWidget* window)
{
    const Widget* current = candidate;
    while (current) {
        if (current == window) {
            return true;
        }
        current = current->getParent();
    }
    return false;
}

/**
 * @brief Adds every font in the user's own fonts folder as a fallback face.
 *
 * The folder is `fonts` in PsyMP3's storage path: `%APPDATA%\PsyMP3\fonts` on
 * Windows, `$XDG_CONFIG_HOME/psymp3/fonts` (`~/.config/psymp3/fonts`)
 * elsewhere. It lives outside the install, so no package upgrade can replace
 * or collide with it, and unlike extra.ttf it takes any number of fonts: one
 * per script, which is how Noto ships them. They are added after extra.ttf and
 * before the bundled notocjk.ttf, so each comes ahead of notocjk.ttf for the
 * codepoints it covers, while notocjk.ttf still supplies CJK, Kana and Hangul
 * for the rest. Files are taken in name order, so a user can rank
 * overlapping fonts by naming them.
 *
 * @param font The font to add the faces to.
 */
void addUserFonts(Font& font)
{
    const std::filesystem::path dir =
        System::pathFromUtf8(System::getStoragePath().to8Bit(true) + "/fonts");
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if ((ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".otc") &&
            entry.is_regular_file(ec)) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    for (const auto& path : files) {
#if defined(_WIN32)
        // FreeType opens files through the narrow API, which cannot reach a
        // non-ASCII path on Windows; read it through a wide path instead.
        const std::string name = TagLib::String(path.wstring()).to8Bit(true);
        std::ifstream in(path, std::ios::binary);
        std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const bool added = !buf.empty() && font.addFallback(buf.data(), buf.size());
#else
        const std::string name = path.string();
        const bool added = font.addFallback(TagLib::String(name, TagLib::String::UTF8));
#endif
        Debug::log("font", added ? "addUserFonts: added " : "addUserFonts: could not load ", name);
    }
}

#if defined(_WIN32)
// Read a whole file addressed by a wide path into `out`. Uses the wide Win32
// file API so non-ASCII install paths work (FreeType's narrow FT_New_Face path
// would not). Returns true only if the entire file was read.
static bool readFileW(const std::wstring& path, std::vector<uint8_t>& out)
{
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = false;
    LARGE_INTEGER sz;
    // Cap at a sane size so a bogus vera.ttf can't request a huge allocation.
    if (GetFileSizeEx(fh, &sz) && sz.QuadPart > 0 && sz.QuadPart < (64LL << 20)) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        ok = ReadFile(fh, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) &&
             got == out.size();
        if (!ok) out.clear();
    }
    CloseHandle(fh);
    return ok;
}

// Load the UI font, preferring an on-disk vera.ttf so users can override the
// bundled font by dropping one next to the exe (checked first, via a wide path)
// or in the working directory (./vera.ttf, ./res/vera.ttf). Only when no disk
// copy is found does it fall back to the copy embedded in the exe (RCDATA
// IDR_VERA_TTF = 2000, see res/psymp3.rc), keeping the binary self-contained by
// default. Always returns a non-null Font (an invalid one as last resort) so
// callers keep the "font is never null" invariant. The file Font ctor throws,
// so those attempts are guarded. (Windows only — Linux loads from the data dir.)
/**
 * @brief Adds the fallback faces for the scripts DejaVu lacks, to whichever
 *        vera.ttf was chosen.
 *
 * First the user's own extra.ttf, if there is one -- beside the exe, then in
 * the working directory -- and the fonts in their fonts folder (see
 * addUserFonts), so that those come first for whatever they cover. Then the
 * bundled notocjk.ttf (RCDATA IDR_NOTOCJK_TTF = 2001), which always supplies
 * CJK, Kana and Hangul: a user's font for another script adds that script
 * without taking these away.
 *
 * @param font The font to add the faces to.
 */
void addFallbackFonts(Font& font)
{
    HMODULE mod = GetModuleHandleW(nullptr);
    bool have_extra = false;
    wchar_t exePath[MAX_PATH];
    DWORD n = GetModuleFileNameW(mod, exePath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        if (wchar_t* slash = wcsrchr(exePath, L'\\')) {
            std::wstring fontPath(exePath, slash + 1);
            fontPath += L"extra.ttf";
            std::vector<uint8_t> buf;
            have_extra = readFileW(fontPath, buf) && font.addFallback(buf.data(), buf.size());
        }
    }
    for (const char* path : {"./extra.ttf", "./res/extra.ttf"}) {
        if (have_extra) {
            break;
        }
        have_extra = font.addFallback(TagLib::String(path));
    }
    addUserFonts(font);
    if (HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(2001),
                                  reinterpret_cast<LPCWSTR>(RT_RCDATA))) {
        if (HGLOBAL h = LoadResource(mod, res)) {
            const void* data = LockResource(h);
            DWORD size = SizeofResource(mod, res);
            if (data && size) {
                font.addFallback(static_cast<const uint8_t*>(data), static_cast<size_t>(size));
            }
        }
    }
}

std::unique_ptr<Font> loadUiFont(int ptsize)
{
    HMODULE mod = GetModuleHandleW(nullptr);

    // 1. vera.ttf next to the executable (independent of the working directory).
    wchar_t exePath[MAX_PATH];
    DWORD n = GetModuleFileNameW(mod, exePath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        if (wchar_t* slash = wcsrchr(exePath, L'\\')) {
            std::wstring fontPath(exePath, slash + 1); // keep the trailing '\\'
            fontPath += L"vera.ttf";
            std::vector<uint8_t> buf;
            if (readFileW(fontPath, buf)) {
                auto f = std::make_unique<Font>(buf.data(), buf.size(), ptsize);
                if (f->isValid()) { addFallbackFonts(*f); return f; }
            }
        }
    }

    // 2. vera.ttf in the current working directory.
    for (const char* path : {"./vera.ttf", "./res/vera.ttf"}) {
        try {
            auto f = std::make_unique<Font>(TagLib::String(path), ptsize);
            if (f->isValid()) { addFallbackFonts(*f); return f; }
        } catch (const std::exception&) { /* try next source */ }
    }

    // 3. Fall back to the copy embedded in the exe.
    if (HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(2000),
                                  reinterpret_cast<LPCWSTR>(RT_RCDATA))) {
        if (HGLOBAL h = LoadResource(mod, res)) {
            const void* data = LockResource(h);
            DWORD size = SizeofResource(mod, res);
            if (data && size) {
                auto f = std::make_unique<Font>(static_cast<const uint8_t*>(data),
                                                static_cast<size_t>(size), ptsize);
                if (f->isValid()) { addFallbackFonts(*f); return f; }
            }
        }
    }
    return std::make_unique<Font>(nullptr, 0, ptsize); // invalid, but non-null
}

// Win32 menu command IDs. Ranges are contiguous so CheckMenuRadioItem can mark
// the active entry per submenu.
namespace {
enum Win32MenuId : unsigned int {
    IDM_FILE_INSERT     = 0xE100,
    IDM_FILE_TEMPLOAD   = 0xE101,
    IDM_FILE_EXIT       = 0xE102,
    IDM_FFT_FIRST       = 0xE110, // 4 modes: Original, Optimized, NeomatIn, NeomatOut
    IDM_DELAY_FIRST     = 0xE120, // 3 delays: 0.5, 1.0, 2.0 (Z, X, C)
    IDM_INTENSITY_FIRST = 0xE130, // 4 levels: scalefactor 1..4
};
} // namespace
#else
/*
 * Where vera.ttf and the window icon live. The path compiled in is where
 * `make install` put them; a relocatable bundle (an AppImage is mounted at a
 * different path on every run) names its own copy in $PSYMP3_DATADIR instead,
 * and a macOS .app carries them in Contents/Resources/data, which SDL reports
 * as its base path when running from a bundle.
 */
static std::string dataDir()
{
    const char* env = getenv("PSYMP3_DATADIR");
    if (env && *env) {
        return std::string(env);
    }
#ifdef __APPLE__
    if (const char* base = SDL_GetBasePath()) {
        const std::string resources(base);
        static const std::string kBundleResources = "Contents/Resources/";
        if (resources.size() >= kBundleResources.size() &&
            resources.compare(resources.size() - kBundleResources.size(), kBundleResources.size(),
                              kBundleResources) == 0) {
            return resources + "data";
        }
    }
#endif
    return std::string(PSYMP3_DATADIR);
}
#endif // _WIN32

bool canReuseAudioForStream(const Audio* audio, Stream* stream)
{
    if (!audio || !stream) {
        return false;
    }

    return static_cast<unsigned int>(audio->getRate()) == stream->getRate() &&
           static_cast<unsigned int>(audio->getChannels()) == stream->getChannels();
}

TagLib::String toUtf8TagString(const std::string& text)
{
    return TagLib::String(text, TagLib::String::UTF8);
}

constexpr unsigned long kSeekResetToStartThresholdMs = 250;
constexpr unsigned long kSeekNaturalEndToleranceMs = 2000;

void logSeekErrorEvent(Stream* stream,
                       const char* event_name,
                       unsigned long requested_pos_ms,
                       unsigned long actual_pos_ms,
                       unsigned long previous_pos_ms,
                       unsigned long total_len_ms,
                       bool stream_eof,
                       bool audio_finished)
{
    const std::string path = stream ? stream->getFilePath().to8Bit(true) : "<unknown>";
    Debug::log("seek_error",
               event_name,
               ": path=",
               path,
               ", requested_ms=",
               requested_pos_ms,
               ", actual_ms=",
               actual_pos_ms,
               ", previous_ms=",
               previous_pos_ms,
               ", length_ms=",
               total_len_ms,
               ", stream_eof=",
               stream_eof,
               ", audio_finished=",
               audio_finished);
}

bool seekUnexpectedlyJumpedToStart(unsigned long requested_pos_ms, unsigned long actual_pos_ms)
{
    return requested_pos_ms > kSeekResetToStartThresholdMs &&
           actual_pos_ms <= kSeekResetToStartThresholdMs;
}

bool seekWouldNaturallyEndTrack(unsigned long requested_pos_ms, unsigned long total_len_ms)
{
    return total_len_ms > 0 &&
           requested_pos_ms + kSeekNaturalEndToleranceMs >= total_len_ms;
}

#ifdef HAVE_DBUS
// The track's cover for MPRIS's mpris:artUrl: the image itself as a data: URI
// rather than a link to it, as KDE's own Elisa publishes it. Empty when the
// track has no cover that can be sent that way.
static std::string mprisArtUrl(Stream* stream)
{
    if (!stream) {
        return std::string();
    }
    const std::optional<PsyMP3::Tag::Picture> cover = stream->getCoverArt();
    return cover ? PsyMP3::Tag::ImageUtils::dataUri(*cover) : std::string();
}
#endif

size_t getPrimeSampleCount(Stream* stream)
{
    if (!stream) {
        return 0;
    }

    // In whole frames: priming that stops inside a frame would leave the
    // decoder thread to start there, with every channel shifted.
    const size_t channels = std::max<size_t>(1, static_cast<size_t>(stream->getChannels()));
    const size_t samples_per_half_second =
        (static_cast<size_t>(stream->getRate()) * channels) / 2;
    const size_t samples = std::max<size_t>(4096, samples_per_half_second);
    return std::max(channels, samples - samples % channels);
}

std::pair<std::vector<AudioSample>, bool> primeLoadedStream(Stream* stream)
{
    if (!stream) {
        return {{}, false};
    }

    return Audio::primeStream(stream, getPrimeSampleCount(stream));
}

std::unique_ptr<Widget> createTestWindowHClient(Font* font)
{
    auto client = std::make_unique<LayoutWidget>(340, 222, false);
    client->setBackgroundColor(255, 255, 255);

    auto status_label = std::make_unique<Label>(
        font, Rect(12, 10, 120, 14), TagLib::String("Checked: No"),
        SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
    auto* status_label_ptr = status_label.get();
    client->addChild(std::move(status_label));

    auto scroll_label = std::make_unique<Label>(
        font, Rect(12, 25, 120, 14), TagLib::String("Scroll: 50%"),
        SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
    auto* scroll_label_ptr = scroll_label.get();
    client->addChild(std::move(scroll_label));

    auto input_label = std::make_unique<Label>(
        font, Rect(12, 40, 120, 14), TagLib::String("&Input:"),
        SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
    auto* input_label_ptr = input_label.get();
    client->addChild(std::move(input_label));

    auto input_status_label = std::make_unique<Label>(
        font, Rect(12, 124, 120, 14), TagLib::String("Text: PsyMP3"),
        SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
    auto* input_status_label_ptr = input_status_label.get();
    client->addChild(std::move(input_status_label));

    auto text_input = std::make_unique<TextInputWidget>(118, 20, font, TagLib::String("PsyMP3"));
    text_input->setPos(Rect(12, 56, 118, 20));
    input_label_ptr->setMnemonicTarget(text_input.get()); // Alt+I
    text_input->setPlaceholder(TagLib::String("Type here"));
    text_input->setOnChange([input_status_label_ptr](const TagLib::String& text) {
        std::string rendered = text.to8Bit(true);
        if (rendered.empty()) {
            rendered = "<empty>";
        }
        input_status_label_ptr->setText(TagLib::String("Text: " + rendered));
    });
    client->addChild(std::move(text_input));

    auto checkbox = std::make_unique<CheckboxWidget>(110, 18, font, TagLib::String("Enable H"), false);
    auto* checkbox_ptr = checkbox.get();
    checkbox->setPos(Rect(12, 82, 110, 18));
    checkbox->setOnToggle([status_label_ptr](bool checked) {
        status_label_ptr->setText(TagLib::String(checked ? "Checked: Yes" : "Checked: No"));
    });
    client->addChild(std::move(checkbox));

    auto button = std::make_unique<ButtonWidget>(72, 24);
    button->setText(TagLib::String("Apply"), font);
    button->setPos(Rect(12, 104, 72, 22));
    button->setOnClick([checkbox_ptr]() {
        checkbox_ptr->setChecked(!checkbox_ptr->isChecked());
    });
    client->addChild(std::move(button));

    auto scrollbar = std::make_unique<ScrollbarWidget>(17, 124, ScrollbarOrientation::Vertical);
    scrollbar->setPos(Rect(142, 10, 16, 124));
    scrollbar->setOnChange([scroll_label_ptr](double value) {
        int percent = static_cast<int>(std::round(value * 100.0));
        scroll_label_ptr->setText(TagLib::String("Scroll: " + std::to_string(percent) + "%"));
    });
    client->addChild(std::move(scrollbar));

    // A combo box with more items than its list shows, so the list scrolls.
    auto country_label = std::make_unique<Label>(
        font, Rect(12, 146, 146, 14), TagLib::String("&Country:"),
        SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
    auto* country_label_ptr = country_label.get();
    client->addChild(std::move(country_label));

    auto picked_label = std::make_unique<Label>(
        font, Rect(12, 188, 146, 14), TagLib::String("Picked: United States"),
        SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
    auto* picked_label_ptr = picked_label.get();
    client->addChild(std::move(picked_label));

    auto combo = std::make_unique<ComboBoxWidget>(146, 20, font);
    combo->setPos(Rect(12, 162, 146, 20));
    country_label_ptr->setMnemonicTarget(combo.get()); // Alt+C

    // The right half: a list view of dummy rows (more than fit, so it
    // scrolls), and a group of radio buttons below it.
    auto list = std::make_unique<ListViewWidget>(154, 130, font);
    list->setPos(Rect(176, 10, 154, 130));
    list->setItems({
        "Alpha", "Bravo", "Charlie", "Delta", "Echo", "Foxtrot",
        "Golf", "Hotel", "India", "Juliett", "Kilo", "Lima",
    });
    client->addChild(std::move(list));

    std::vector<RadioButtonWidget*> radios;
    int radio_y = 146;
    for (const char* text : {"This", "That", "Whatever"}) {
        auto radio = std::make_unique<RadioButtonWidget>(140, 18, font, TagLib::String(text));
        radio->setPos(Rect(176, radio_y, 140, 18));
        radios.push_back(radio.get());
        client->addChild(std::move(radio));
        radio_y += 20;
    }
    RadioButtonWidget::makeGroup(radios);
    radios.front()->setSelected();
    const std::vector<TagLib::String> countries = {
        "Australia", "Brazil", "Canada", "France", "Germany", "India",
        "Japan", "Mexico", "United Kingdom", "United States",
    };
    combo->setItems(countries);
    combo->setSelectedIndex(9);
    combo->setOnChange([picked_label_ptr, countries](int index) {
        picked_label_ptr->setText(TagLib::String("Picked: ") + countries[static_cast<size_t>(index)]);
    });
    client->addChild(std::move(combo));

    return client;
}

// Client area of the URL dialog (Player::showUrlDialog): "URL:" and a text
// field on one row, OK and Cancel right-aligned below. Enter in the field is
// OK and Escape is Cancel.
class UrlDialogClient : public LayoutWidget {
public:
    static constexpr int WIDTH = 360;
    static constexpr int HEIGHT = 68;

    explicit UrlDialogClient(Font* font)
        : LayoutWidget(WIDTH, HEIGHT, false)
    {
        // Matches the white the window frame fills the client with on refresh.
        setBackgroundColor(255, 255, 255);

        auto label = std::make_unique<Label>(font, Rect(MARGIN, 13, 34, 14), TagLib::String("&URL:"),
                                             SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
        Label* label_ptr = label.get();
        addChild(std::move(label));

        const int input_x = MARGIN + 36;
        auto input = std::make_unique<TextInputWidget>(WIDTH - input_x - MARGIN, 20, font);
        m_input = input.get();
        label_ptr->setMnemonicTarget(m_input); // Alt+U
        m_input->setPos(Rect(input_x, 10, WIDTH - input_x - MARGIN, 20));
        m_input->setOnSubmit([this] { submit(); });
        m_input->setOnCancel([this] { cancel(); });
        addChild(std::move(input));

        const int cancel_x = WIDTH - MARGIN - BUTTON_W;
        const int ok_x = cancel_x - BUTTON_GAP - BUTTON_W;
        // OK is the default button: Enter fires it when the field isn't focused.
        addButton("OK", ok_x, font, [this] { submit(); })->setDefault(true);
        addButton("Cancel", cancel_x, font, [this] { cancel(); });
    }

    // OK / Enter, with the field's text (UTF-8).
    void setOnOk(std::function<void(const std::string&)> cb) { m_on_ok = std::move(cb); }
    // Cancel / Escape.
    void setOnCancel(std::function<void()> cb) { m_on_cancel = std::move(cb); }
    // The field, for the Player to focus (through focusWidget, so no control
    // of another class elsewhere keeps focus too).
    TextInputWidget* input() const { return m_input; }

private:
    static constexpr int MARGIN = 10;
    static constexpr int BUTTON_W = 72;
    static constexpr int BUTTON_H = 22;
    static constexpr int BUTTON_GAP = 8;

    ButtonWidget* addButton(const char* label, int x, Font* font, std::function<void()> on_click)
    {
        auto button = std::make_unique<ButtonWidget>(BUTTON_W, BUTTON_H);
        ButtonWidget* ptr = button.get();
        button->setText(TagLib::String(label), font);
        button->setPos(Rect(x, HEIGHT - MARGIN - BUTTON_H, BUTTON_W, BUTTON_H));
        button->setOnClick(std::move(on_click));
        addChild(std::move(button));
        return ptr;
    }

    // Both run the callback through a copy: it may close the dialog.
    void submit()
    {
        if (m_on_ok) {
            auto on_ok = m_on_ok;
            on_ok(m_input->getText().to8Bit(true));
        }
    }
    void cancel()
    {
        if (m_on_cancel) {
            auto on_cancel = m_on_cancel;
            on_cancel();
        }
    }

    TextInputWidget* m_input = nullptr; // owned via addChild()
    std::function<void(const std::string&)> m_on_ok;
    std::function<void()> m_on_cancel;
};

// Client area for the "P" (Shift+P) test window: a live view of the running
// playlist — a scrolling ListViewWidget above a row of edit buttons. The list
// mirrors the playlist; edits go through the Player (Playlist is the source of
// truth) and then the view is reloaded. layout() re-flows on every resize: the
// list fills the space above the buttons, and the buttons share the width
// equally (resizing, not just repositioning) pinned to the bottom edge.
class PlaylistManagerClient : public LayoutWidget {
public:
    PlaylistManagerClient(int width, int height, Font* font, Player* player)
        : LayoutWidget(width, height, false)
        , m_font(font)
        , m_player(player)
    {
        // The window frame force-fills the client surface white on refresh/resize,
        // so match that here to avoid a one-frame mismatch.
        setBackgroundColor(255, 255, 255);

        // The search field (Edit -> Search), above the list when shown.
        // Created before the list so that Tab reaches it first; hidden and
        // disabled until asked for, which keeps it out of the tab order and
        // deaf to clicks. The list is filtered again on every edit.
        // Its label comes and goes with it, and names it for Alt+A (Alt+S is
        // the main window's Settings menu).
        m_search_label_w = font->measureWidth(std::string("Search:")) + SEARCH_LABEL_GAP;
        auto search_label = std::make_unique<Label>(font, Rect(MARGIN, MARGIN, m_search_label_w, SEARCH_LABEL_H),
                                                    TagLib::String("Se&arch:"),
                                                    SDL_Color{0, 0, 0, 255}, SDL_Color{255, 255, 255, 255});
        m_search_label = search_label.get();
        m_search_label->setVisible(false);
        addChild(std::move(search_label));

        auto search = std::make_unique<TextInputWidget>(width - 2 * MARGIN, SEARCH_H, font);
        m_search = search.get();
        m_search_label->setMnemonicTarget(m_search);
        m_search->setVisible(false);
        m_search->setEnabled(false);
        m_search->setOnChange([this](const TagLib::String& text) { setFilter(text); });
        // Escape puts the search away rather than closing the whole window.
        m_search->setOnCancel([this] { setSearchShown(false); });
        addChild(std::move(search));

        auto list = std::make_unique<ListViewWidget>(width - 2 * MARGIN,
                                                     height - 2 * MARGIN - BUTTON_H - BUTTON_GAP, font);
        m_list = list.get();
        m_list->setPos(Rect(MARGIN, MARGIN, m_list->getPos().width(), m_list->getPos().height()));
        // Double-click a row to jump playback to that track.
        m_list->setOnActivate([this](int i) { m_player->playlistManagerJumpTo(trackOfRow(i)); });
        // Delete key on the focused list removes the selected rows, like the
        // Delete button.
        m_list->setOnDelete([this](int, int) { removeSelection(); });
        // Drag the selected rows to move them as a block; keep them selected
        // but leave the viewport where the drop happened.
        m_list->setOnReorder([this](int first, int last, int to) {
            if (isFiltered()) {
                // The rows shown are not neighbours in the playlist, so there
                // is no one place "between these two" means. Put the rows
                // back as they were.
                reloadRows(m_list->getSelectionAnchor(), m_list->getSelectedIndex(),
                           /*keep_viewport=*/true);
                return;
            }
            const int shift = to - first;
            const int anchor = m_list->getSelectionAnchor() + shift;
            const int cursor = m_list->getSelectedIndex() + shift;
            m_player->playlistManagerMove(first, last, to);
            reloadSelection(anchor, cursor, /*keep_viewport=*/true);
        });
        // The keys the context menu lists beyond the list's own Enter and
        // Delete: Ctrl+C copies the cursor row's path (one row selected, as
        // the menu item requires), Ctrl+Up/Down move the selection like Move
        // Up and Move Down. (PgUp/PgDn page, as in any list.)
        m_list->setOnKey([this](const SDL_keysym& keysym) {
            // Copying is ⌘C on macOS; moving keeps Ctrl, as ⌘Up/Down are taken there.
            const bool ctrl = (keysym.mod & SDL_KMOD_CTRL) != 0;
            const bool other_mods = (keysym.mod & (SDL_KMOD_ALT | SDL_KMOD_SHIFT)) != 0;
            if (PsyMP3::Core::shortcutHeld(keysym.mod) && !other_mods && keysym.sym == SDLK_C) {
                const int first = m_list->getSelectionFirst();
                if (first >= 0 && first == m_list->getSelectionLast()) {
                    m_player->playlistManagerCopyPath(trackOfRow(first));
                }
                return true;
            }
            if (ctrl && !other_mods && (keysym.sym == SDLK_UP || keysym.sym == SDLK_DOWN)) {
                moveSelection(keysym.sym == SDLK_UP ? -1 : 1);
                return true;
            }
            return false;
        });
        // Right-click a row for a context menu of the same actions as the
        // buttons, acting on the selection (the list keeps a multi-row
        // selection when the click lands inside it).
        m_list->setOnContextMenu([this](int row, int rx, int ry) {
            const int count = static_cast<int>(m_list->itemCount());
            const int first = m_list->getSelectionFirst();
            const int last = m_list->getSelectionLast();
            std::vector<MenuItem> entries;
            const int track = trackOfRow(row);
            // Moving is for the whole playlist: greyed out while a search
            // shows only part of it.
            const bool can_move = !isFiltered();
            entries.push_back(MenuItem::command("Play", [this, track] { m_player->playlistManagerJumpTo(track); },
                                                true, "Enter"));
            entries.push_back(MenuItem::command("Delete", [this] { removeSelection(); }, first >= 0, "Del"));
            entries.push_back(MenuItem::command("Move Up", [this] { moveSelection(-1); },
                                                can_move && first > 0, "Ctrl+Up"));
            entries.push_back(MenuItem::command("Move Down", [this] { moveSelection(1); },
                                                can_move && last >= 0 && last < count - 1, "Ctrl+Dn"));
            entries.push_back(MenuItem::sep());
            // One path at a time: greyed out while several rows are selected.
            entries.push_back(MenuItem::command("Copy Path", [this, track] { m_player->playlistManagerCopyPath(track); },
                                                first == last, PsyMP3::Core::shortcutHint("C")));
            m_context->setEntries(std::move(entries));
            Rect lp = m_list->getPos();
            m_context->openAt(lp.x() + rx, lp.y() + ry);
        });
        addChild(std::move(list));

        // Delete / Move Up / Move Down operate on every selected row as a block;
        // Add Next / Add To End open the file chooser and queue into the playlist.
        m_buttons[0] = makeButton("Delete", [this]() { removeSelection(); });
        m_buttons[1] = makeButton("Move Up", [this]() { moveSelection(-1); });
        m_buttons[2] = makeButton("Move Down", [this]() { moveSelection(1); });
        m_buttons[3] = makeButton("Add Next", [this]() {
            // Remember the selected track before the insert shifts its index.
            TagLib::String keep = selectedTrackPath();
            m_player->playlistManagerAddNext();
            reload(reselectIndex(keep));
        });
        m_buttons[4] = makeButton("Add To End", [this]() {
            TagLib::String keep = selectedTrackPath();
            m_player->playlistManagerAddEnd();
            reload(reselectIndex(keep));
        });
        // The Add buttons need the file chooser; grey them out when it's absent.
        m_buttons[3]->setEnabled(m_player->hasFileDialog());
        m_buttons[4]->setEnabled(m_player->hasFileDialog());

        // File menu (Load/Save Playlist). A full-client-sized overlay added LAST
        // so its dropdown renders above the list and it gets first crack at
        // clicks (closing on an outside click); non-bar clicks fall through to
        // the widgets beneath. Greyed out without a file-dialog toolkit.
        auto menu = std::make_unique<MenuBarWidget>(width, height, font);
        m_menu = menu.get();
        using MI = MenuBarWidget::Item;
        auto fd = [this] { return m_player->hasFileDialog(); };
        std::vector<MI> file_items;
        // URLs need no file chooser, so these are enabled in every build.
        file_items.push_back(MI::leaf("Add URL &Next...", [this] { m_player->playlistManagerAddUrlNext(); }));
        file_items.push_back(MI::leaf("Add URL To &End...", [this] { m_player->playlistManagerAddUrlEnd(); }));
        file_items.push_back(MI::sep());
        file_items.push_back(MI::leaf("&Load Playlist...", [this] {
            m_player->playlistManagerLoad();
            reload(m_player->playlistManagerCurrentIndex());
        }, nullptr, "", fd));
        file_items.push_back(MI::leaf("&Save Playlist...", [this] {
            m_player->playlistManagerSave();
        }, nullptr, "", fd));
        file_items.push_back(MI::sep());
        // Checkmark reflects the persisted state; toggling saves the setting.
        file_items.push_back(MI::leaf("&Persist Playlist",
            [this] { m_player->togglePersistPlaylist(); },
            [this] { return m_player->getPersistPlaylist(); }));
        m_menu->addMenu("&File", std::move(file_items));
        // Edit -> Search shows the search field above the list; choosing it
        // again puts the field away and gives the list its room back.
        std::vector<MI> edit_items;
        edit_items.push_back(MI::leaf("&Search",
            [this] { setSearchShown(!m_search_shown); },
            [this] { return m_search_shown; }));
        m_menu->addMenu("&Edit", std::move(edit_items));
        addChild(std::move(menu));

        // Right-click context menu overlay, added last so it sits above
        // everything (including the File menu) and gets clicks first while open.
        auto ctx = std::make_unique<ContextMenuWidget>(width, height, font);
        m_context = ctx.get();
        addChild(std::move(ctx));

        reload(m_player->playlistManagerCurrentIndex());
        layout(width, height);
        // Open on the playing track, about mid-list where the ends allow,
        // once the list has its size (and so its row count).
        m_list->centerOn(m_list->getSelectedIndex());
    }

    // The list widget, exposed so the Player can drive the external-drop
    // insertion bar (SDL_EVENT_DROP_POSITION) and hit-test the drop point.
    ListViewWidget* list() const { return m_list; }

    // Rebuild the list from the playlist, then select the track at playlist
    // position `desired_sel` (clamped; with a search on, the nearest row at or
    // after it). By default the selection is scrolled into view (open, button
    // edits); keep_viewport leaves the scroll position strictly alone — used
    // for refreshes triggered by drag-and-drop and other background changes,
    // where snapping back to the highlighted row would yank the view away
    // from where the user just was.
    void reload(int desired_sel, bool keep_viewport = false)
    {
        reloadSelection(desired_sel, desired_sel, keep_viewport);
    }

    // The same, selecting the run from `anchor` to `cursor`, both playlist
    // positions.
    void reloadSelection(int anchor, int cursor, bool keep_viewport = false)
    {
        rebuildRows();
        selectRows(rowOfTrack(anchor), rowOfTrack(cursor), keep_viewport);
    }

    // The same again, but selecting by row in the list as shown. The two
    // differ only while a search is filtering the list.
    void reloadRows(int anchor_row, int cursor_row, bool keep_viewport = false)
    {
        rebuildRows();
        selectRows(anchor_row, cursor_row, keep_viewport);
    }

    // Where in the playlist files dropped at `gap` in the list as shown
    // should go: before the track of the row below the gap, or after the
    // last row's track.
    int playlistIndexForGap(int gap) const
    {
        const int rows = static_cast<int>(m_row_tracks.size());
        if (gap < 0) {
            return gap;
        }
        if (gap < rows) {
            return m_row_tracks[gap];
        }
        return rows > 0 ? m_row_tracks[rows - 1] + 1 : m_track_count;
    }

    // Show the search field above the list, or put it away. Putting it away
    // clears the search, so the whole playlist is listed again.
    void setSearchShown(bool shown)
    {
        if (shown == m_search_shown) {
            if (shown) m_player->focusWidget(m_search);
            return;
        }
        m_search_shown = shown;
        m_search_label->setVisible(shown);
        m_search->setVisible(shown);
        m_search->setEnabled(shown);
        const Rect size = getPos();
        if (shown) {
            layout(size.width(), size.height());
            m_player->focusWidget(m_search);
        } else {
            // Before the field is cleared and the list refilled: note which
            // track the cursor is on, to end up on it in the full list.
            const int track = trackOfRow(m_list->getSelectedIndex());
            m_search->setText(TagLib::String());
            m_filter.clear();
            layout(size.width(), size.height());
            reload(track >= 0 ? track : m_player->playlistManagerCurrentIndex());
            m_player->focusWidget(m_list);
        }
    }

    // Refresh when the playlist changes from outside the manager (Open Track,
    // Clear Playlist, the startup populator, ...) — detected via the generation
    // counter once per rendered frame. Preserve the user's selected row (clamped)
    // rather than jumping to the playing track, and debounce so a burst of
    // changes (the startup populator) doesn't rebuild the whole list every frame.
    void recursiveBlitTo(Surface& target, const Rect& parent_absolute_pos) override
    {
        if (m_player->playlistGeneration() != m_last_generation) {
            Uint32 now = SDL_GetTicks();
            if (now - m_last_reload_ms >= RELOAD_DEBOUNCE_MS) {
                // Abandon any in-progress drag and close the context menu: their
                // captured indices refer to the pre-change list. This path fires
                // for changes made outside the manager's own buttons — external
                // file drops, the startup populator, Open Track — so the view
                // must stay where the user left it, not snap to the selection.
                m_list->cancelDrag();
                m_context->close();
                reloadRows(m_list->getSelectionAnchor(), m_list->getSelectedIndex(),
                           /*keep_viewport=*/true);
                m_last_reload_ms = now;
            }
        }
        LayoutWidget::recursiveBlitTo(target, parent_absolute_pos);
    }

    // Delete needs at least one track; Move Up/Down need at least two to have
    // anywhere to move. (The Add buttons are gated on the file chooser instead.)
    void updateButtonStates()
    {
        const int count = static_cast<int>(m_list->itemCount());
        // Moving is for the whole playlist, not for the part a search shows.
        const bool can_move = count >= 2 && !isFiltered();
        m_buttons[0]->setEnabled(count >= 1); // Delete
        m_buttons[1]->setEnabled(can_move);   // Move Up
        m_buttons[2]->setEnabled(can_move);   // Move Down
    }

    // Reposition/resize children for a client area of w x h. Two button rows are
    // pinned to the bottom: Delete/Move Up/Move Down, then Add Next/Add To End
    // below them. The list fills the space above both rows. Every button shares
    // its row's width equally, so all of it reflows with the window.
    void layout(int w, int h)
    {
        m_menu->resize(w, h);    // spans the client; the bar sits along the top
        m_context->resize(w, h); // full-client overlay for the right-click menu

        int list_top = MenuBarWidget::BAR_H + MARGIN;         // below the menu bar
        const int avail = std::max(1, w - 2 * MARGIN);
        // The search field, when shown, takes the top of that and the list
        // starts below it.
        m_search_label->setPos(Rect(MARGIN, list_top + (SEARCH_H - SEARCH_LABEL_H) / 2,
                                    m_search_label_w, SEARCH_LABEL_H));
        m_search->setGeometry(Rect(MARGIN + m_search_label_w, list_top,
                                   std::max(1, avail - m_search_label_w), SEARCH_H));
        if (m_search_shown) {
            list_top += SEARCH_H + BUTTON_GAP;
        }
        const int row2_y = h - MARGIN - BUTTON_H;              // Add row (bottom)
        const int row1_y = row2_y - BUTTON_GAP - BUTTON_H;     // edit row

        int list_w = avail;
        int list_h = std::max(1, row1_y - BUTTON_GAP - list_top);
        m_list->setPos(Rect(MARGIN, list_top, list_w, list_h)); // anchor below the bar
        m_list->resize(list_w, list_h);

        auto lay_row = [&](std::initializer_list<ButtonWidget*> row, int y) {
            int n = static_cast<int>(row.size());
            int bw = std::max(1, (avail - (n - 1) * BUTTON_GAP) / n);
            int x = MARGIN;
            for (ButtonWidget* b : row) { b->setGeometry(Rect(x, y, bw, BUTTON_H)); x += bw + BUTTON_GAP; }
        };
        lay_row({ m_buttons[0], m_buttons[1], m_buttons[2] }, row1_y); // Delete/Up/Down
        lay_row({ m_buttons[3], m_buttons[4] }, row2_y);               // Add Next/To End
    }

private:
    static constexpr int MARGIN = 8;
    static constexpr int BUTTON_H = 24;
    static constexpr int BUTTON_GAP = 6;
    static constexpr int NUM_BUTTONS = 5;
    static constexpr Uint32 RELOAD_DEBOUNCE_MS = 100; // cap external-refresh rate
    static constexpr int SEARCH_H = 20;
    static constexpr int SEARCH_LABEL_H = 14;
    static constexpr int SEARCH_LABEL_GAP = 6; // between the label and the field

    bool isFiltered() const { return !m_filter.empty(); }

    // Playlist position of the track shown in `row`, or -1 for no such row.
    int trackOfRow(int row) const
    {
        return (row >= 0 && row < static_cast<int>(m_row_tracks.size())) ? m_row_tracks[row] : -1;
    }

    // The row showing the track at playlist position `track`; when a search
    // has filtered that track out, the first row after where it would be
    // (or the last row). Clamped by selectRows().
    int rowOfTrack(int track) const
    {
        const auto it = std::lower_bound(m_row_tracks.begin(), m_row_tracks.end(), track);
        return static_cast<int>(it - m_row_tracks.begin());
    }

    // Lowercase one UTF-16 unit for matching: ASCII, Latin-1, Greek and
    // Cyrillic capitals, by their fixed offsets. Done here, not with
    // towlower(), whose answer depends on a locale PsyMP3 never sets.
    // Typographic apostrophes (U+2018, U+2019, U+02BC) become the ASCII one,
    // so "we're" typed on a keyboard finds a tag spelled "We’re".
    static wchar_t foldCase(wchar_t c)
    {
        if (c == 0x2018 || c == 0x2019 || c == 0x02BC) return L'\'';
        if (c >= L'A' && c <= L'Z') return c + 0x20;
        if (c >= 0x00C0 && c <= 0x00DE && c != 0x00D7) return c + 0x20;
        if (c >= 0x0391 && c <= 0x03A9 && c != 0x03A2) return c + 0x20;
        if (c >= 0x0410 && c <= 0x042F) return c + 0x20;
        if (c >= 0x0400 && c <= 0x040F) return c + 0x50;
        return c;
    }

    static std::wstring foldCase(const TagLib::String& text)
    {
        std::wstring folded = text.toWString();
        for (wchar_t& c : folded) {
            c = foldCase(c);
        }
        return folded;
    }

    // The search field changed: take its words, and list again. Called for
    // every character typed or deleted.
    void setFilter(const TagLib::String& text)
    {
        std::vector<std::wstring> words;
        std::wstring word;
        for (wchar_t c : foldCase(text)) {
            if (c == L' ' || c == L'\t') {
                if (!word.empty()) words.push_back(std::move(word));
                word.clear();
            } else {
                word.push_back(c);
            }
        }
        if (!word.empty()) words.push_back(std::move(word));
        if (words == m_filter) {
            return; // only spacing changed
        }
        // Stay on the track the cursor is on, if the new search still shows
        // it; otherwise on the nearest one after it.
        const int track = trackOfRow(m_list->getSelectedIndex());
        m_list->cancelDrag();
        m_context->close();
        m_filter = std::move(words);
        reload(std::max(track, 0));
    }

    // Fill the list from the playlist: every track, or with a search on, the
    // tracks whose label contains every word of it, in any order and without
    // regard to case. Rows keep their playlist numbers.
    void rebuildRows()
    {
        std::vector<TagLib::String> labels = m_player->playlistManagerLabels();
        m_track_count = static_cast<int>(labels.size());
        m_row_tracks.clear();
        if (isFiltered()) {
            std::vector<TagLib::String> shown;
            for (int i = 0; i < m_track_count; ++i) {
                const std::wstring label = foldCase(labels[i]);
                const bool matches = std::all_of(m_filter.begin(), m_filter.end(),
                    [&label](const std::wstring& w) { return label.find(w) != std::wstring::npos; });
                if (matches) {
                    m_row_tracks.push_back(i);
                    shown.push_back(labels[i]);
                }
            }
            labels = std::move(shown);
        } else {
            m_row_tracks.resize(labels.size());
            std::iota(m_row_tracks.begin(), m_row_tracks.end(), 0);
        }
        // Keep the viewport where it is; selectRows() only scrolls if the
        // cursor actually falls outside it (and not even then when asked to
        // keep the viewport).
        m_list->setItems(labels, /*preserve_scroll=*/true);
        updateButtonStates();
        // Remember the generation we just synced to, so the per-frame check
        // doesn't re-reload after our own edits.
        m_last_generation = m_player->playlistGeneration();
    }

    // Select the run of rows from `anchor` to `cursor`, each clamped.
    void selectRows(int anchor, int cursor, bool keep_viewport)
    {
        const int rows = static_cast<int>(m_list->itemCount());
        if (rows <= 0) {
            return;
        }
        auto clamp_row = [rows](int r) { return std::max(0, std::min(r, rows - 1)); };
        m_list->setSelectionRange(clamp_row(anchor), clamp_row(cursor),
                                  /*ensure_visible=*/!keep_viewport);
    }

    // Remove every selected row, then select the row that took the first one's
    // place.
    void removeSelection()
    {
        const int first = m_list->getSelectionFirst();
        const int last = m_list->getSelectionLast();
        if (first < 0) {
            return;
        }
        if (isFiltered()) {
            // Neighbours in the list, not in the playlist: one at a time,
            // from the bottom so the positions above stay good.
            for (int row = last; row >= first; --row) {
                const int track = trackOfRow(row);
                if (track >= 0) {
                    m_player->playlistManagerRemove(track, track);
                }
            }
        } else {
            m_player->playlistManagerRemove(first, last);
        }
        reloadRows(first, first);
    }

    // Move the selected rows one place up (delta -1) or down (+1) as a block,
    // keeping them selected with the anchor and cursor where they were.
    void moveSelection(int delta)
    {
        if (isFiltered()) {
            return; // see updateButtonStates()
        }
        const int first = m_list->getSelectionFirst();
        const int last = m_list->getSelectionLast();
        if (first < 0 || first + delta < 0 || last + delta >= static_cast<int>(m_list->itemCount())) {
            return;
        }
        const int anchor = m_list->getSelectionAnchor() + delta;
        const int cursor = m_list->getSelectedIndex() + delta;
        m_player->playlistManagerMove(first, last, first + delta);
        reloadSelection(anchor, cursor);
    }

    // Path of the currently selected track (empty if none), captured before a
    // mutation so the same track can be re-selected afterwards.
    TagLib::String selectedTrackPath() const
    {
        const int track = trackOfRow(m_list->getSelectedIndex());
        return track >= 0 ? m_player->playlistPathAt(track) : TagLib::String();
    }

    // Playlist position to select after a reload: the remembered track's new
    // position if it still exists, else that of the current list selection.
    int reselectIndex(const TagLib::String& keep) const
    {
        if (!keep.isEmpty()) {
            long idx = m_player->playlistIndexOfPath(keep);
            if (idx >= 0) return static_cast<int>(idx);
        }
        return std::max(0, trackOfRow(m_list->getSelectedIndex()));
    }

    ButtonWidget* makeButton(const char* label, std::function<void()> on_click)
    {
        // A sane default so the button reads correctly even before layout() sizes
        // it to its share of the row width.
        auto button = std::make_unique<ButtonWidget>(72, BUTTON_H);
        button->setText(TagLib::String(label), m_font);
        button->setOnClick(std::move(on_click));
        ButtonWidget* raw = button.get();
        addChild(std::move(button));
        return raw;
    }

    Font* m_font;
    Player* m_player;
    ListViewWidget* m_list = nullptr;
    TextInputWidget* m_search = nullptr;
    Label* m_search_label = nullptr;
    int m_search_label_w = 0;
    bool m_search_shown = false;
    // The search in force: its words, case-folded; empty for no search.
    std::vector<std::wstring> m_filter;
    // Playlist position of the track in each row of the list, ascending; and
    // how many tracks the playlist had when the rows were last built.
    std::vector<int> m_row_tracks;
    int m_track_count = 0;
    ButtonWidget* m_buttons[NUM_BUTTONS] = { nullptr, nullptr, nullptr, nullptr, nullptr };
    MenuBarWidget* m_menu = nullptr;
    ContextMenuWidget* m_context = nullptr;
    uint64_t m_last_generation = 0; // playlist generation the list was last synced to
    Uint32 m_last_reload_ms = 0;    // last external-refresh time, for debouncing
};

}

/**
 * @brief Converts an integer to a zero-padded decimal string.
 * @param number Number to format.
 * @param width  Minimum field width; 0 means no padding.
 * @return Formatted string.
 */
static std::string convertInt(long number, int width = 0) {
    std::stringstream ss;
    if (width > 0) {
        ss << std::setw(width) << std::setfill('0');
    }
    ss << number;
    return ss.str();
}


/**
 * @brief Constructs the Player object.
 *
 * Starts the background track-loader thread, initialises the Last.fm
 * scrobbler, and on D-Bus builds, creates the MPRIS manager. The
 * application window and audio subsystem are not created until
 * `Initialize()` is called.
 */
Player::Player() : m_rng(std::random_device{}()) {
    Debug::log("player", "PsyMP3 version ", PSYMP3_VERSION, ".");

    m_loader_active = true;
    m_loading_track = false;
    m_preloading_track = false;
    m_automated_test_mode = false;
    m_automated_test_track_count = 0;
    m_show_mpris_errors = true;
    m_loader_thread = std::thread(&Player::loaderThreadLoop, this);
    
    // Initialize Last.fm scrobbling
    m_lastfm = std::make_unique<LastFM>();
    m_discord = std::make_unique<DiscordPresence>();
    m_track_start_time = 0;
    m_track_scrobbled = false;
    m_volume = 0.75f; // default 75%; loadSettings() overrides from psymp3.conf if present
    loadSettings(); // volume + EQ state from psymp3.conf (applied to each Audio on creation)
    // AFTER loadSettings: applying the member before it is read from
    // psymp3.conf published presence for users who had turned it off.
    m_discord->setEnabled(m_discord_presence);

#ifdef HAVE_DBUS
    m_mpris_manager = std::make_unique<PsyMP3::MPRIS::MPRISManager>(this);
    auto init_result = m_mpris_manager->initialize();
    if (!init_result.isSuccess()) {
        Debug::log("mpris", "MPRIS initialization failed: ", init_result.getError());
        // Continue without MPRIS - graceful degradation
        m_mpris_manager.reset();
    } else {
        Debug::log("mpris", "MPRIS initialized successfully");
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    // The system's commands arrive from inside its event handling; they are
    // carried out from the event loop, like every other request.
    PsyMP3::Core::MacNowPlaying::start([](PsyMP3::Core::MacNowPlaying::Command command, uint64_t position_ms) {
        Player::synthesizeUserEvent(MEDIA_COMMAND, reinterpret_cast<void*>(static_cast<intptr_t>(command)),
                                    reinterpret_cast<void*>(static_cast<uintptr_t>(position_ms)));
    });
#endif
}

/**
 * @brief Destroys the Player object.
 *
 * Resets the `Audio` subsystem (joining the audio thread), shuts down MPRIS,
 * joins the loader and playlist-populator threads, and clears the Windows
 * now-playing status.
 */
// Last.fm credentials-test worker plumbing. The worker owns only the shared
// state block so the dialog can close mid-handshake, but its thread handle
// lives here so ~Player can reap it — a worker running past main() races
// curl/OpenSSL static teardown. The struct has external linkage (outside the
// anonymous namespace) because it becomes a member type of the named dialog
// class below — -Wsubobject-linkage rejects internal-linkage member types.
struct LastFmTestState {
    std::mutex mutex;
    std::string result;
    bool done = false;
};
namespace {
std::thread s_lastfm_test_worker;
std::weak_ptr<LastFmTestState> s_lastfm_test_state;
} // namespace

Player::~Player() {
    saveSettings(); // persist volume + EQ state before teardown
    ContextMenuWidget::setDefaultFont(nullptr); // ours; it goes with us

    // Reap the Last.fm credentials-test worker (bounded by wsCall's 10s
    // timeout; it only blocks when quitting moments after a Test on a dead
    // network). Letting it run past main() races static teardown.
    if (s_lastfm_test_worker.joinable()) {
        s_lastfm_test_worker.join();
    }

    // Stop audio first to join decoder threads before deleting other members
    audio.reset();

    // Notify all windows that the application is shutting down
    if (ApplicationWidget::isInitialized()) {
        ApplicationWidget::getInstance().notifyShutdown();
    }
    
#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->shutdown();
        m_mpris_manager.reset();
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    PsyMP3::Core::MacNowPlaying::stop();
#endif
    if (m_loader_active) {
        // A load stuck on a stalled station must not hold this join.
        abortInflightLoad();
        // Set the flag under m_loader_queue_mutex (the loader's wait predicate
        // mutex) so a store+notify can't be lost between the loader's predicate
        // check and its block, which would hang join() forever.
        {
            std::lock_guard<std::mutex> lock(m_loader_queue_mutex);
            m_loader_active = false;
        }
        m_loader_queue_cv.notify_one();
        if (m_loader_thread.joinable()) {
            m_loader_thread.join();
        }
    }

    if (m_playlist_populator_thread.joinable()) {
        m_playlist_populator_thread.join();
    }
#ifdef _WIN32
    if (system) system->clearNowPlaying();
#endif
}

/**
 * @brief Synthesizes and pushes a key down and key up event into the SDL event queue.
 * This is useful for programmatically triggering key press actions.
 * @param kpress The SDL_Keycode symbol for the key to be pressed.
 */
void Player::synthesizeKeyEvent(SDL_Keycode kpress) {
    SDL_Event event{};
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.key = kpress;  // SDL3 flattened keysym onto the event
    SDL_PushEvent(&event);
    event.type = SDL_EVENT_KEY_UP;
    SDL_PushEvent(&event);
}

/**
 * @brief Synthesizes and pushes a custom user event into the SDL event queue.
 * This is the primary mechanism for inter-thread communication, allowing background threads
 * to safely notify the main thread of completed work or required actions.
 * @param code The integer code identifying the user event.
 * @param data1 A pointer to the first data payload.
 * @param data2 A pointer to the second data payload.
 */
bool Player::synthesizeUserEvent(int code, void *data1, void* data2) {
    SDL_Event event{};

    event.type = SDL_EVENT_USER;
    event.user.code = code;
    event.user.data1 = data1;
    event.user.data2 = data2;

    // SDL_PushEvent returns 1 when queued, 0 if filtered, negative on error.
    return SDL_PushEvent(&event) == 1;
}

/**
 * @brief A static timer callback function for SDL_AddTimer.
 * This function is called periodically by an SDL timer to push a GUI update event
 * into the queue, ensuring the UI remains responsive even when no other events are occurring.
 * @param interval The timer interval.
 * @param param A user-defined parameter (unused).
 * @return The interval for the next timer call.
 */
Uint32 Player::AppLoopTimer(void* param, SDL_TimerID timerID, Uint32 interval) {
    // Skip while a frame is already rendering (guiRunning) OR a modal file dialog
    // has the main thread blocked (dialogOpen). Queuing RUN_GUI_ITERATION in
    // either case just backlogs the event queue, and for a dialog the whole
    // backlog would then be drained in one burst on return, freezing the UI.
    if (Player::s_unlimited_fps.load(std::memory_order_relaxed)) {
        // Unlimited FPS: handleRunGuiIterationEvent() queues its own successor,
        // so queuing here every tick would grow the event queue without bound.
        // Act only as a watchdog: restart the chain if no iteration has started
        // for a full period (the chain died, e.g. an event was dropped).
        if (!Player::guiRunning && !Player::dialogOpen &&
            SDL_GetTicks() - Player::s_last_gui_iteration_tick.load(std::memory_order_relaxed) >= kUnlimitedWatchdogMs)
            Player::synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
    } else if (!Player::guiRunning && !Player::dialogOpen)
        Player::synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
    else
        Debug::log("timer", "skipped");

    // Return the current period rather than the one we were called with, so a
    // Target-FPS change takes effect on the very next tick.
    (void)interval;
    return Player::s_app_loop_interval_ms.load(std::memory_order_relaxed);
}

/**
 * @brief Requests the asynchronous loading of a track for immediate playback.
 * This method adds a 'PlayNow' request to a queue, which is processed by a background
 * loader thread. This prevents the UI from freezing during file I/O and decoding.
 * @param path The file path of the track to load and play.
 */
void Player::requestTrackLoad(TagLib::String path) {
    Debug::log("loader", "Player::requestTrackLoad(", path.to8Bit(true), ") called.");
    m_cursor_unplayed = false;
    // Whatever is loading now -- a superseded track, or a preload of the next
    // one -- is no longer wanted; a stalled station must not make this wait.
    abortInflightLoad();
    if (m_loading_track) {
        // Supersede rather than drop: record the latest requested track and
        // issue it when the in-flight load settles. Dropping it silently left
        // the playlist cursor (already advanced by nextTrack/prevTrack/jumpTo)
        // pointing at a track that never loaded, desyncing navigation and the
        // now-playing metadata. A newer request overrides an older pending one.
        Debug::log("loader", "Load in flight; queuing latest request to supersede: ", path.to8Bit(true));
        m_pending_load_path = path;
        m_pending_load_active = true;
        return;
    }
    // A fresh, user-driven load means playback is wanted: cancel any pending
    // stop-cancellation from a superseded sequence.
    m_cancel_inflight_load = false;
    m_loading_track = true;
    m_preloading_track = false; // A "play now" request cancels any pending preload
    m_preload_failed = false; // The track about to play may preload its successor
    m_next_stream.reset(); // Clear any existing preloaded stream
    m_next_stream_primed_samples.clear();
    m_next_stream_primed_eof = false;

    // Update UI to show "loading" state
    updateInfo(true);
    
    // Push request to queue and notify loader thread
    {
        std::lock_guard<std::mutex> lock(m_loader_queue_mutex);
        m_loader_queue.push({LoadRequestType::PlayNow, path, {}});
    }
    m_loader_queue_cv.notify_one();
}

/**
 * @brief Requests the asynchronous pre-loading of the next track in the playlist.
 * This is typically called when the current track is nearing its end. The pre-loaded
 * stream is held in `m_next_stream` for a seamless transition.
 * @param path The file path of the track to preload.
 */
void Player::requestTrackPreload(const TagLib::String& path) {
    if (m_loading_track || m_preloading_track || m_next_stream) return;
    m_preloading_track = true;
    {
        std::lock_guard<std::mutex> lock(m_loader_queue_mutex);
        m_loader_queue.push({LoadRequestType::Preload, path, {}});
    }
    m_loader_queue_cv.notify_one();
}

/**
 * @brief Requests the asynchronous loading of a ChainedStream.
 * This is used for "hidden track" sequences, where multiple short audio files
 * are treated as a single, continuous stream.
 * @param paths A vector of file paths to be chained together.
 */
void Player::requestChainedStreamLoad(const std::vector<TagLib::String>& paths) {
    if (m_loading_track || m_preloading_track || m_next_stream) return;
    m_preloading_track = true;
    {
        std::lock_guard<std::mutex> lock(m_loader_queue_mutex);
        m_loader_queue.push({LoadRequestType::PreloadChained, "", paths});
    }
    m_loader_queue_cv.notify_one();
}

/**
 * @brief The main loop for the background track loader thread.
 * This thread waits for load requests to appear in a queue. When a request is
 * received, it opens the corresponding media file (which can be a blocking operation)
 * and then posts a success or failure event back to the main thread with the result.
 * This design keeps the UI responsive.
 */
/**
 * @brief Abort the stream connections of the load in flight, if there is one.
 */
void Player::abortInflightLoad() {
    std::lock_guard<std::mutex> lock(m_load_abort_mutex);
    if (m_load_abort_group) {
        Debug::log("loader", "Player: aborting the load in flight");
        m_load_abort_group->abort();
    }
}

void Player::loaderThreadLoop() {
    System::setThisThreadName("track-loader");
    while (m_loader_active) {
        TrackLoadRequest request;
        {
            std::unique_lock<std::mutex> lock(m_loader_queue_mutex);
            m_loader_queue_cv.wait(lock, [this]{
                return !m_loader_queue.empty() || !m_loader_active;
            });
            if (!m_loader_active) break; // Exit condition
            request = m_loader_queue.front();
            m_loader_queue.pop();
        } // Unlock mutex before blocking I/O

        Stream* new_stream = nullptr;
        TagLib::String error_msg;
        size_t num_chained = 1;
        std::vector<AudioSample> primed_samples;
        bool primed_eof = false;

        // The stream connections this load opens join this group, so a skip,
        // stop or quit can abort them instead of waiting out a stalled station.
        auto abort_group = std::make_shared<PsyMP3::IO::HTTP::StreamAbortGroup>();
        {
            std::lock_guard<std::mutex> lock(m_load_abort_mutex);
            m_load_abort_group = abort_group;
        }
        PsyMP3::IO::HTTP::StreamAbortGroup::Scope abort_scope(abort_group);

        try {
            // Own the stream via unique_ptr until priming succeeds, so a throw
            // from primeLoadedStream() frees it (and its open file handle)
            // instead of leaking the sole raw pointer.
            std::unique_ptr<Stream> stream_holder;
            switch (request.type) {
                case LoadRequestType::PlayNow:
                case LoadRequestType::Preload:
                    stream_holder = MediaFile::open(request.path);
                    num_chained = 1;
                    break;
                case LoadRequestType::PreloadChained:
                    stream_holder = std::make_unique<ChainedStream>(request.paths);
                    num_chained = request.paths.size();
                    break;
            }

            if (stream_holder) {
                auto primed = primeLoadedStream(stream_holder.get());
                primed_samples = std::move(primed.first);
                primed_eof = primed.second;
            }
            // Priming succeeded; hand ownership to the raw pointer the result
            // carries to the main thread.
            new_stream = stream_holder.release();
        } catch (const std::exception& e) {
            error_msg = e.what();
            new_stream = nullptr; // stream_holder freed by RAII during unwind
        }

        // The load is over. Its connections now belong to the stream (if
        // any), which plays on: aborting the group must no longer reach them.
        // An abort that came in during the load still fails the result.
        {
            std::lock_guard<std::mutex> lock(m_load_abort_mutex);
            if (abort_group->isAborted() && new_stream) {
                delete new_stream;
                new_stream = nullptr;
                error_msg = "load aborted";
            }
            abort_group->detach();
            m_load_abort_group.reset();
        }

        // Synthesize event back to main thread
        auto* result = new TrackLoadResult(); // Allocated on heap, freed by main thread
        result->request_type = request.type;
        result->stream = new_stream;
        result->error_message = error_msg;
        result->num_chained_tracks = num_chained;
        result->primed_samples = std::move(primed_samples);
        result->primed_eof = primed_eof;

        int success_event = (request.type == LoadRequestType::PlayNow) ? TRACK_LOAD_SUCCESS : TRACK_PRELOAD_SUCCESS;
        int failure_event = (request.type == LoadRequestType::PlayNow) ? TRACK_LOAD_FAILURE : TRACK_PRELOAD_FAILURE;

        if (!synthesizeUserEvent(new_stream ? success_event : failure_event, result, nullptr)) {
            // The event was dropped (e.g. queue full). The main thread will
            // never see it, so free what we own here and release the loading
            // latch — otherwise the stream/result leak and requestTrackLoad
            // would reject every future request for the rest of the session.
            delete result->stream;
            delete result;
            if (request.type == LoadRequestType::PlayNow) {
                m_loading_track = false;
            } else {
                m_preloading_track = false;
            }
        }
    }
}

/**
 * @brief The main loop for the background playlist populator thread.
 * This thread is responsible for parsing command-line arguments and adding them
 * to the playlist. This is done in the background to allow the main window to
 * appear immediately on startup, without waiting for file system access.
 * @param args The vector of command-line arguments passed to the application.
 */
void Player::playlistPopulatorLoop(const std::vector<std::string>& args) {
    System::setThisThreadName("playlist-populator");

    if (args.empty()) return; // Nothing to do

    // Session restore resumes at a saved playlist index. Population is
    // incremental, so don't fire START_FIRST_TRACK until enough entries exist
    // to cover that index - firing on the first entry would make
    // findFirstPlayableTrack() clamp a not-yet-populated index back to 0.
    // (Read once: armed before this thread starts, cleared only after the
    // start event is consumed.)
    const long resume_index = m_restore_session_track;
    bool started_first_track = false;

    for (const std::string& arg : args) {
        const TagLib::String source(arg, TagLib::String::UTF8);
        std::vector<Playlist::Entry> resolved_entries = Playlist::resolveInlineSources({source});

        if (resolved_entries.empty()) {
            Debug::log("playlist", "Player::playlistPopulatorLoop(): No playable entries resolved from ", source.to8Bit(true));
            continue;
        }

        for (const auto& entry : resolved_entries) {
            try {
                if (playlist->addEntry(entry) && !started_first_track &&
                    (resume_index < 0 || playlist->entries() > resume_index)) {
                    synthesizeUserEvent(START_FIRST_TRACK, nullptr, nullptr);
                    started_first_track = true;
                }
            } catch (const std::exception& e) {
                Debug::log("playlist", "Player::playlistPopulatorLoop(): Failed to add resolved entry ", entry.path.to8Bit(true), ": ", e.what());
            }
        }
    }

    // The saved index can exceed the reloaded playlist (the session file
    // shrank or entries failed to resolve): start anyway and let
    // findFirstPlayableTrack() clamp to the last entry.
    if (!started_first_track && playlist->entries() > 0) {
        synthesizeUserEvent(START_FIRST_TRACK, nullptr, nullptr);
    }
}

void Player::handleTrackSeamlessSwapEvent() {
    // This event is triggered when a track ends and a preloaded track is ready.
    // A queued event (e.g. an 'N' keypress -> requestTrackLoad) can reset
    // m_next_stream after this swap was posted, or a duplicate swap event can
    // arrive after the std::move below already consumed it. If it's gone, a
    // load is already in flight; do nothing rather than destroying the live
    // Audio and throwing in the Audio constructor on a null stream (which would
    // also desync the playlist via handleUnplayableTrack).
    if (!m_next_stream) {
        Debug::log("audio", "Player::handleTrackSeamlessSwapEvent(): m_next_stream is null, skipping swap");
        return;
    }

    // A station that ended (lost past its reconnections): its last song counts if heard long enough.
    scrobbleLiveTitleOnLeaving();
    const bool recreate_audio = !canReuseAudioForStream(audio.get(), m_next_stream.get());

    try {
        if (recreate_audio) {
            // Different audio format, need to recreate Audio object
            Debug::log("audio", "Audio format changed, recreating Audio object for seamless transition.");
            audio.reset();
            auto owned_stream = std::move(m_next_stream);
            audio = std::make_unique<Audio>(std::move(owned_stream),
                                            fft.get(),
                                            mutex.get(),
                                            std::move(m_next_stream_primed_samples),
                                            m_next_stream_primed_eof);
            audio->setVolume(m_volume);
            applySpectrumFeed();
            applyAudioPowerSaver();
            applyEqStateToAudio();
        } else {
            // Same audio format, can seamlessly switch streams
            Debug::log("audio", "Performing seamless stream transition.");
            auto owned_stream = std::move(m_next_stream);
            audio->setStream(std::move(owned_stream),
                             std::move(m_next_stream_primed_samples),
                             m_next_stream_primed_eof);
        }
    } catch (const std::exception& e) {
        const std::string error_message = std::string("Seamless audio transition failed: ") + e.what();
        Debug::log("audio", "Player::handleTrackSeamlessSwapEvent(): ", error_message);
        m_next_stream.reset();
        m_next_stream_primed_samples.clear();
        m_next_stream_primed_eof = false;
        showNotification(error_message, NotificationType::Error);
        if (!handleUnplayableTrack()) {
            stop();
            updateInfo(false, toUtf8TagString(error_message));
        }
        return;
    }

    m_next_stream_primed_samples.clear();
    m_next_stream_primed_eof = false;
    m_preload_failed = false; // The swapped-in track may preload its own successor

    // Advance the playlist for the track(s) that just finished
    for (size_t i = 0; i < (m_num_tracks_in_current_stream > 0 ? m_num_tracks_in_current_stream : 1); ++i) {
        playlist->next();
    }
    // The swapped-in stream may itself be a ChainedStream representing N
    // playlist entries; carry its track count forward so its eventual end
    // advances the playlist by N, not 1. (Previously reset to 0, replaying the
    // chained tracks.)
    m_num_tracks_in_current_stream = m_num_tracks_in_next_stream;
    m_num_tracks_in_next_stream = 0;

    // Update stream pointer and start scrobbling for new track
    stream = audio->getCurrentStream();
    refreshMediaInfoWindow();
    refreshAlbumArt();

    // Ensure the audio device is actually running. When the next track's format
    // differs, the branch above constructs a NEW Audio, whose SDL device starts
    // paused (m_playing=false) — and nothing else on this path unpauses it, so
    // the track sat silent at the very start until the user toggled pause.
    // Seeking never helped because resetBuffer() does not touch the device's
    // pause state. Mirrors the play(true) in handleTrackLoadSuccessEvent; the
    // state guard keeps a paused player paused, and it is a no-op for the
    // same-format branch that reuses the already-running device.
    if (audio && state == PlayerState::Playing) {
        audio->play(true);
    }

    // Replace the now-current playlist entry's metadata with the track's live
    // tags, exactly as the manual/PlayNow load path does — so a track that
    // starts by natural end-of-track transition (seamless swap) also refreshes
    // its Playlist Manager row, not just when double-clicked. The cursor was
    // advanced just above, so getPosition() points at the swapped-in track.
    updatePlaylistRowFromStream();

    startScrobblingForStream();

    // Notify now-playing listeners of the new track. The seamless-swap path
    // (a track ending into a preloaded one) must do this just like the manual
    // load path in handleTrackLoadSuccessEvent(); otherwise MPRIS clients never
    // see the metadata change on natural track end.
#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updatePlaybackStatus(PsyMP3::MPRIS::PlaybackStatus::Playing);
        if (stream) {
            m_mpris_manager->updateMetadata(
                stream->getArtist().to8Bit(true),
                stream->getTitle().to8Bit(true),
                stream->getAlbum().to8Bit(true),
                static_cast<uint64_t>(stream->getLength()) * 1000,
                mprisArtUrl(stream)
            );
        }
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    publishMacNowPlaying();
#endif
#ifdef _WIN32
    if (system && stream) system->announceNowPlaying(stream->getArtist(), stream->getTitle(), stream->getAlbum());
#endif

    // Update GUI and lyrics for the new stream
    updateInfo(false, "");
    if (m_lyrics_widget) {
        if (stream) {
            m_lyrics_widget->setLyrics(stream->getLyrics());
        } else {
            m_lyrics_widget->clearLyrics();
        }
    }
}

void Player::handleDoSavePlaylistEvent() {
    if (playlist) {
        System::createStoragePath(); // Ensure the directory exists before writing.
        TagLib::String save_path = System::getStoragePath() + "/playlist.m3u";
        playlist->savePlaylist(save_path);
        showToast("Current playlist saved!");
    }
}

void Player::handleShowNotificationEvent(std::pair<std::string, NotificationType>* data) {
    if (data) {
        std::string msg = data->first;
        NotificationType type = data->second;

        bool show = true;
        Uint32 duration = 2000;
        std::string prefix = "";

        switch (type) {
            case NotificationType::Info:
                break;
            case NotificationType::Warning:
                prefix = "Warning: ";
                duration = 3000;
                break;
            case NotificationType::Error:
                prefix = "Error: ";
                duration = 4000;
                break;
            case NotificationType::MPRISError:
                if (!m_show_mpris_errors) show = false;
                prefix = "MPRIS Error:\n";
                duration = 4000;
                break;
        }

        if (show) {
            showToast(prefix + msg, duration);
        }
        delete data;
    }
}

void Player::handleDoSetLoopModeEvent(LoopMode mode) {
    m_loop_mode = mode;
    std::string toastMsg = "Loop: ";
    // Only consumed under HAVE_DBUS below; keep it set unconditionally (the enum
    // type is always available) but mark it maybe-unused for --disable-mpris.
    [[maybe_unused]] PsyMP3::MPRIS::LoopStatus mprisEnum = PsyMP3::MPRIS::LoopStatus::None;
    switch(m_loop_mode) {
        case LoopMode::None:
            toastMsg += "None";
            mprisEnum = PsyMP3::MPRIS::LoopStatus::None;
            break;
        case LoopMode::One:
            toastMsg += "One";
            mprisEnum = PsyMP3::MPRIS::LoopStatus::Track;
            break;
        case LoopMode::All:
            toastMsg += "All";
            mprisEnum = PsyMP3::MPRIS::LoopStatus::Playlist;
            break;
    }
    showToast(toastMsg);
#ifdef HAVE_DBUS
    if (m_mpris_manager) {
         m_mpris_manager->updateLoopStatus(mprisEnum);
    }
#endif
}

/**
 * @brief Toggles whether MPRIS D-Bus errors are shown as on-screen toast notifications.
 *
 * Flips `m_show_mpris_errors` and shows a confirmation toast.
 */
void Player::toggleMPRISErrorNotifications() {
    m_show_mpris_errors = !m_show_mpris_errors;
    std::string state = m_show_mpris_errors ? "ON" : "OFF";
    showToast("MPRIS Errors: " + state);
}

/**
 * @brief Queues a notification message to be displayed on the main thread.
 *
 * The message is heap-allocated and handed to the SDL event queue as a
 * `SHOW_NOTIFICATION` user event.  The main thread frees the allocation.
 *
 * @param message Message text.
 * @param type    Severity / category (`Info`, `Warning`, `Error`, `MPRISError`).
 */
void Player::showNotification(const std::string& message, NotificationType type) {
    auto* data = new std::pair<std::string, NotificationType>(message, type);
    if (!synthesizeUserEvent(SHOW_NOTIFICATION, data, nullptr)) {
        // Push failed (queue full, or the event subsystem is quiescing at
        // shutdown): the main thread will never free the payload, so do it
        // here — same discipline as the loader thread's failure path.
        delete data;
    }
}

/**
 * @brief Advances to the next track in the playlist.
 * @param advance_count The number of tracks to advance by. Defaults to 1.
 * @return `true` if a track was successfully loaded, `false` if the playlist is empty
 * or the end was reached without wrapping.
 */
void Player::nextTrack(size_t advance_count) {
    m_navigation_direction = 1;
    if (advance_count == 0) advance_count = 1;
    if (!playlist || playlist->entries() == 0) {
        stop();
        return;
    }

    // Tracks were queued into an empty playlist while something outside it was
    // playing: the cursor already denotes the first queued track, so play it
    // instead of advancing past it. Checked before the wrap test below, which
    // would otherwise stop playback outright when a single track was queued.
    if (m_cursor_unplayed) {
        const long pos = playlist->getPosition();
        m_skip_attempts = 0;
        requestTrackLoad(playlist->getTrack(pos));
        return;
    }

    // End-of-playlist handling applies to both shuffle and sequential order:
    // unless we are looping the whole playlist, running past the end stops (or
    // quits when unattended) instead of wrapping.
    if (m_loop_mode != LoopMode::All && playlist->advanceWouldWrap(advance_count)) {
        if (m_unattended_quit) {
            synthesizeUserEvent(QUIT_APPLICATION, nullptr, nullptr);
            return;
        }
        stop();
        updateInfo();
        return;
    }

    if (playlist->isShuffle()) {
        TagLib::String next_path;
        for (size_t i = 0; i < advance_count; ++i) {
            next_path = playlist->next();
        }
        m_skip_attempts = 0;
        requestTrackLoad(next_path);
        return;
    }

    long new_pos = playlist->getPosition();
    for (size_t i = 0; i < advance_count; ++i) {
        new_pos++;
    }

    if (new_pos >= playlist->entries()) { // LoopMode::All: wrap to the start
        new_pos = 0;
    }

    playlist->setPosition(new_pos);
    m_skip_attempts = 0; // Reset skip counter for new navigation
    requestTrackLoad(playlist->getTrack(new_pos));
}

/**
 * @brief Moves to the previous track in the playlist.
 * @return `true` always.
 */
void Player::prevTrack(void) {
    m_navigation_direction = -1;
    if (!playlist || playlist->entries() == 0) return;

    if (playlist->isShuffle()) {
        // At the start of the shuffle order, honor the loop mode the same way the
        // sequential path does below: LoopMode::None restarts the current track
        // rather than wrapping to the end of the shuffle order.
        if (m_loop_mode != LoopMode::All && playlist->retreatWouldWrap()) {
            seekTo(0);
            return;
        }
        TagLib::String prev_path = playlist->prev();
        m_skip_attempts = 0;
        requestTrackLoad(prev_path);
        return;
    }

    long new_pos = playlist->getPosition() - 1;

    if (new_pos < 0) {
        if (m_loop_mode == LoopMode::All) {
            new_pos = playlist->entries() - 1; // Wrap to end
        } else { // LoopMode::None
            seekTo(0); // Go to start of current track
            return;
        }
    }

    playlist->setPosition(new_pos);
    m_skip_attempts = 0; // Reset skip counter for new navigation
    requestTrackLoad(playlist->getTrack(new_pos));
}

namespace {
// Extensions accepted by the open/insert choosers and by drag-and-drop: every
// demuxable media format plus the playlist formats PsyMP3 reads (M3U, PLS,
// XSPF, ASX), so playlist files are selectable/droppable too.
std::vector<std::string> chooserExtensions()
{
    std::vector<std::string> exts = MediaFile::getSupportedExtensions();
    for (const char* playlist : {"m3u", "m3u8", "pls", "xspf", "asx", "wax", "wvx"}) {
        exts.push_back(playlist);
    }
    return exts;
}

// Turn chosen file paths into playlist entries, expanding any selected playlist
// files (.m3u/.m3u8) into their constituent tracks — the same expansion the
// command-line/startup path uses. A plain media file resolves to one entry.
std::vector<Playlist::Entry> expandChosenPaths(const std::vector<std::string>& paths)
{
    std::vector<TagLib::String> sources;
    sources.reserve(paths.size());
    for (const std::string& p : paths) {
        sources.emplace_back(p, TagLib::String::UTF8);
    }
    return Playlist::resolveInlineSources(sources);
}

// Lowercased extension (without the dot) of a UTF-8 path; empty if none.
std::string lowerExtension(const std::string& path)
{
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || path.find_first_of("/\\", dot + 1) != std::string::npos) {
        return {};
    }
    std::string ext = path.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext;
}

// UTF-8 bytes of a filesystem path. u8string() is std::string under C++17 but
// std::u8string (char8_t) under C++20; copy the bytes so both compile.
std::string pathToUtf8(const std::filesystem::path& path)
{
    auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

// Expand a drag-and-drop batch into openable paths, in drop order. Directories
// are walked recursively for supported media files (sorted, so play order
// doesn't depend on filesystem iteration order); loose files are kept when
// they are a supported media format or a .m3u/.m3u8 playlist; anything else is
// silently ignored. Playlists inside dropped directories are NOT collected, so
// an album folder shipping its own .m3u doesn't yield every track twice.
std::vector<std::string> expandDroppedPaths(const std::vector<std::string>& dropped)
{
    // The format registry stores extensions in uppercase ("FLAC", "MP3", ...);
    // lowercase both sides so the comparison is case-insensitive.
    auto lowered = [](std::vector<std::string> exts) {
        for (std::string& e : exts) {
            std::transform(e.begin(), e.end(), e.begin(), ::tolower);
        }
        return exts;
    };
    const std::vector<std::string> media_exts = lowered(MediaFile::getSupportedExtensions());
    const std::vector<std::string> loose_exts = lowered(chooserExtensions());
    auto has_ext_in = [](const std::string& path, const std::vector<std::string>& exts) {
        // A URL is taken whatever it is called: radio streams have names like
        // ".../zc7001", and what they are is found out by opening them.
        if (path.find("://") != std::string::npos) {
            return true;
        }
        const std::string ext = lowerExtension(path);
        return !ext.empty() && std::find(exts.begin(), exts.end(), ext) != exts.end();
    };

    std::vector<std::string> paths;
    for (const std::string& item : dropped) {
        std::error_code ec;
        const std::filesystem::path fs_item = System::pathFromUtf8(item);
        if (std::filesystem::is_directory(fs_item, ec)) {
            std::vector<std::string> found;
            auto it = std::filesystem::recursive_directory_iterator(
                fs_item, std::filesystem::directory_options::skip_permission_denied, ec);
            while (!ec && it != std::filesystem::recursive_directory_iterator()) {
                std::error_code entry_ec;
                if (it->is_regular_file(entry_ec)) {
                    std::string p = pathToUtf8(it->path());
                    if (has_ext_in(p, media_exts)) {
                        found.push_back(std::move(p));
                    }
                }
                it.increment(ec);
            }
            std::sort(found.begin(), found.end());
            paths.insert(paths.end(), std::make_move_iterator(found.begin()),
                         std::make_move_iterator(found.end()));
        } else if (has_ext_in(item, loose_exts)) {
            paths.push_back(item);
        }
    }
    return paths;
}
} // namespace

/**
 * @brief Replace the running playlist with the given (playlist-expanded)
 *        paths and start playing the first resulting track. Shared tail of
 *        the Ctrl+O chooser and the drag-and-drop path. A batch that expands
 *        to nothing leaves the current playlist and playback untouched.
 */
void Player::openPathsReplacingPlaylist(const std::vector<std::string>& paths)
{
    if (!playlist) {
        return;
    }
    std::vector<Playlist::Entry> entries = expandChosenPaths(paths);
    if (entries.empty()) {
        return; // e.g. only empty/invalid playlist files
    }
    playlist->clear();
    playlist->insertEntries(0, entries);
    playlist->setPosition(0);
    m_skip_attempts = 0;
    requestTrackLoad(playlist->getTrack(0));
}

/**
 * @brief SDL_EVENT_DROP_COMPLETE: commit the drop batch accumulated in
 *        m_dropped_paths exactly like "Open" — recurse into directories,
 *        filter to supported formats, and replace the playlist with the
 *        result, playing from the first track.
 */
void Player::openDroppedPaths()
{
    std::vector<std::string> paths = expandDroppedPaths(m_dropped_paths);
    Debug::log("player", "Drag-and-drop: ", m_dropped_paths.size(), " item(s) dropped, ",
               paths.size(), " openable path(s) after expansion");
    m_dropped_paths.clear();

    // Consume the hover gap and clear the live insertion bar regardless of
    // outcome. Prefer the widget's indicator: the edge auto-scroll keeps it
    // pinned to the moving boundary while the list crawls under a stationary
    // pointer, whereas m_pm_drop_gap only updates on DROP_POSITION events.
    int gap = m_pm_drop_gap;
    if (m_pm_list && m_pm_list->getDropIndicator() >= 0) {
        gap = m_pm_list->getDropIndicator();
    }
    m_pm_drop_gap = -1;
    if (m_pm_list) {
        m_pm_list->setDropIndicator(-1);
    }

    if (paths.empty()) {
        return;
    }

    if (gap >= 0 && m_pm_list && playlist) {
        // Dropped onto the Playlist Manager's list: insert the files at the
        // hovered gap instead of replacing the playlist. insertEntries keeps
        // the playback cursor on the current track (so playback is undisturbed)
        // and bumps the playlist generation, so the manager's per-frame check
        // reloads the list view automatically.
        std::vector<Playlist::Entry> entries = expandChosenPaths(paths);
        if (!entries.empty()) {
            // The gap is between rows as listed; with a search filtering the
            // list those are not playlist positions.
            playlist->insertEntries(m_pm_gap_to_track ? m_pm_gap_to_track(gap) : gap, entries);
        }
        return;
    }

    openPathsReplacingPlaylist(paths);
}

bool Player::dropPointToListGap(float win_x, float win_y, int& out_gap) const
{
    if (!m_test_window_p || !m_pm_list) {
        return false;
    }
    ListViewWidget* list = m_pm_list;
    Widget* client = m_test_window_p->getClientArea();
    if (!client) {
        return false;
    }
    // SDL drop coordinates are in window pixels; the widget tree works in
    // logical coordinates, so divide by the display scale as the mouse path does.
    const int scale = screen ? std::max(1, screen->getLogicalScale()) : 1;
    const int lx = static_cast<int>(win_x / scale);
    const int ly = static_cast<int>(win_y / scale);

    // Absolute logical rect of the list = window frame origin + client-area
    // offset within the frame + list offset within the client.
    const Rect win = m_test_window_p->getPos();
    const Rect cpos = client->getPos();
    const Rect lpos = list->getPos();
    const int list_x = win.x() + cpos.x() + lpos.x();
    const int list_y = win.y() + cpos.y() + lpos.y();

    if (lx < list_x || lx >= list_x + lpos.width() ||
        ly < list_y || ly >= list_y + lpos.height()) {
        return false;
    }
    out_gap = list->dropGapAt(ly - list_y);
    return true;
}

void Player::updateDropIndicator(float win_x, float win_y)
{
    m_pm_drop_gap = -1;
    if (m_test_window_p && m_pm_list) {
        Widget* client = m_test_window_p->getClientArea();
        if (client) {
            // Same window-to-widget mapping as dropPointToListGap(), but without
            // its bounds check: the widget wants out-of-bounds coordinates too,
            // to drive the edge auto-scroll while the pointer hovers above or
            // below the rows (the returned gap is pinned to the visible edge).
            const int scale = screen ? std::max(1, screen->getLogicalScale()) : 1;
            const Rect win = m_test_window_p->getPos();
            const Rect cpos = client->getPos();
            const Rect lpos = m_pm_list->getPos();
            const int rel_x = static_cast<int>(win_x / scale) - (win.x() + cpos.x() + lpos.x());
            const int rel_y = static_cast<int>(win_y / scale) - (win.y() + cpos.y() + lpos.y());
            m_pm_drop_gap = m_pm_list->externalDropHover(rel_x, rel_y);
        }
    }
    if (m_pm_list) {
        m_pm_list->setDropIndicator(m_pm_drop_gap);
    }
}

#ifdef HAVE_FILEDIALOG
namespace {
// RAII flag held for the lifetime of a blocking native chooser. See
// Player::dialogOpen and AppLoopTimer: it stops the app-loop timer from
// backlogging RUN_GUI_ITERATION events while the dialog owns the main thread.
struct DialogFlagGuard {
    DialogFlagGuard() { Player::dialogOpen = true; }
    ~DialogFlagGuard() { Player::dialogOpen = false; }
    DialogFlagGuard(const DialogFlagGuard&) = delete;
    DialogFlagGuard& operator=(const DialogFlagGuard&) = delete;
};
} // namespace

/**
 * @brief Ctrl+O: open a multi-select native chooser and REPLACE the running
 *        playlist with the chosen track(s), then start playing the first one.
 *        Cancelling the dialog leaves the current playlist untouched.
 */
void Player::openTracksReplacingPlaylist()
{
    if (!playlist) {
        return;
    }
    std::vector<std::string> paths;
    {
        DialogFlagGuard dialog_guard;
        paths = PsyMP3::Core::FileDialog::openFiles(
            true, "Open track(s)", chooserExtensions());
    }
    if (paths.empty()) {
        return; // cancelled: keep the existing playlist and playback
    }
    openPathsReplacingPlaylist(paths);
}

/**
 * @brief Open a multi-select native chooser and queue the chosen (playlist-
 *        expanded) track(s) at `insert_at`, without interrupting the current
 *        track. If nothing is playing, playback starts at the first queued
 *        track. Backs "Queue Track Next..." and "Queue Track...".
 */
void Player::queueTracks(QueueMode mode, const char* dialog_title)
{
    if (!playlist) {
        return;
    }
    std::vector<std::string> paths;
    {
        DialogFlagGuard dialog_guard;
        paths = PsyMP3::Core::FileDialog::openFiles(
            true, dialog_title, chooserExtensions());
    }
    if (paths.empty()) {
        return;
    }
    queuePaths(mode, paths);
}
#endif // HAVE_FILEDIALOG

void Player::queuePaths(QueueMode mode, const std::vector<std::string>& paths)
{
    if (!playlist) {
        return;
    }
    std::vector<Playlist::Entry> entries = expandChosenPaths(paths);
    if (entries.empty()) {
        return; // e.g. only empty/invalid playlist files were chosen
    }

    // Resolve the insertion index only now that the chooser or URL dialog has
    // closed. Capturing it before would misplace the tracks if a track
    // transition advanced the cursor while the dialog was open.
    const long size = playlist->entries();
    long insert_at;
    if (mode == QueueMode::AfterCurrent) {
        const long pos = playlist->getPosition();
        insert_at = (pos < 0) ? 0 : pos + 1;
    } else {
        insert_at = size;
    }
    if (insert_at < 0 || insert_at > size) {
        insert_at = size;
    }
    playlist->insertEntries(insert_at, entries);

    // Refresh the "Playlist: n/N" label so the new total shows immediately,
    // whether or not a track is currently playing.
    updateInfo();

    // If nothing is playing, start with the first queued track; otherwise the
    // current track keeps playing and the queued tracks follow it in order.
    if (state == PlayerState::Stopped || !stream) {
        playlist->setPosition(insert_at);
        m_skip_attempts = 0;
        requestTrackLoad(playlist->getTrack(insert_at));
    } else if (size == 0) {
        // The playlist was empty, so whatever is playing came from outside it
        // (a temporary track). insertEntries() leaves the cursor on the first
        // queued track rather than shifting it out of range, and that track has
        // not been played yet, so the next advance must not step over it.
        m_cursor_unplayed = true;
    }
}

#ifdef HAVE_FILEDIALOG
// "I": queue after the current track (plays next).
void Player::queueTracksNext()
{
    queueTracks(QueueMode::AfterCurrent, "Queue track(s) next");
}

// Queue at the end of the playlist.
void Player::queueTracksEnd()
{
    queueTracks(QueueMode::AtEnd, "Queue track(s)");
}

/**
 * @brief "L" key: open a single-select native chooser and play the chosen file
 *        in place of the current track WITHOUT modifying the playlist. The
 *        playlist cursor is untouched, so the next track change (natural end or
 *        user navigation) resumes normal playlist flow and this override is
 *        forgotten.
 */
void Player::openTemporaryTrackDialog()
{
    std::vector<std::string> paths;
    {
        DialogFlagGuard dialog_guard;
        paths = PsyMP3::Core::FileDialog::openFiles(
            false, "Load temporary track", MediaFile::getSupportedExtensions());
    }
    if (paths.empty()) {
        return;
    }
    requestTrackLoad(TagLib::String(paths.front(), TagLib::String::UTF8));
}
#endif // HAVE_FILEDIALOG

/**
 * @brief Empty the playlist and stop playback (nothing left to play).
 */
void Player::clearPlaylist()
{
    if (!playlist) {
        return;
    }
    playlist->clear();
    stop();
    updateInfo();
}

bool Player::hasFileDialog() const
{
#ifdef HAVE_FILEDIALOG
    return true;
#else
    return false;
#endif
}

std::vector<TagLib::String> Player::playlistManagerLabels() const
{
    std::vector<TagLib::String> labels;
    if (!playlist) {
        return labels;
    }
    // One consistent snapshot under the playlist lock, so a concurrent add/remove
    // can't produce a torn list.
    std::vector<Playlist::TrackInfo> snap = playlist->snapshot();
    labels.reserve(snap.size());
    for (size_t i = 0; i < snap.size(); ++i) {
        // 1-based position prefix: "1. Artist - Title".
        TagLib::String prefix = TagLib::String(std::to_string(i + 1)) + ". ";
        const Playlist::TrackInfo& info = snap[i];
        const bool have_artist = !info.artist.isEmpty();
        const bool have_title = !info.title.isEmpty();
        if (have_artist && have_title) {
            labels.push_back(prefix + info.artist + " - " + info.title);
        } else if (have_title) {
            // Only a title (e.g. the filename stem used for an untagged file):
            // show it alone rather than pairing it with a bogus "Unknown" artist.
            labels.push_back(prefix + info.title);
        } else if (have_artist) {
            labels.push_back(prefix + info.artist);
        } else {
            // Fall back to the file's basename when tags are missing/unloaded.
            std::string p = info.path.to8Bit(true);
            size_t slash = p.find_last_of("/\\");
            labels.push_back(prefix + TagLib::String(slash == std::string::npos ? p : p.substr(slash + 1),
                                                     TagLib::String::UTF8));
        }
    }
    return labels;
}

long Player::playlistManagerCurrentIndex() const
{
    if (!playlist || playlist->entries() <= 0) {
        return -1;
    }
    return playlist->getPosition();
}

uint64_t Player::playlistGeneration() const
{
    return playlist ? playlist->generation() : 0;
}

TagLib::String Player::playlistPathAt(long index) const
{
    if (!playlist) {
        return TagLib::String();
    }
    auto info = playlist->getTrackInfo(index);
    return info ? info->path : TagLib::String();
}

long Player::playlistIndexOfPath(const TagLib::String& path) const
{
    if (!playlist || path.isEmpty()) {
        return -1;
    }
    std::vector<Playlist::TrackInfo> snap = playlist->snapshot();
    for (size_t i = 0; i < snap.size(); ++i) {
        if (snap[i].path == path) {
            return static_cast<long>(i);
        }
    }
    return -1;
}

void Player::playlistManagerRemove(long first, long last)
{
    if (playlist && playlist->removeTracks(first, last)) {
        updateInfo();
    }
}

void Player::playlistManagerMove(long first, long last, long to)
{
    if (playlist && playlist->moveTracks(first, last, to)) {
        updateInfo();
    }
}

void Player::playlistManagerJumpTo(long index)
{
    if (!playlist || index < 0 || index >= playlist->entries()) {
        return;
    }
    playlist->setPosition(index);
    m_skip_attempts = 0;
    requestTrackLoad(playlist->getTrack(index));
    updateInfo();
}

void Player::playlistManagerCopyPath(long index)
{
    const std::string path = Playlist::toAbsoluteLocalPath(playlistPathAt(index).to8Bit(true));
    if (path.empty()) {
        return;
    }
    if (!SDL_SetClipboardText(path.c_str())) {
        showToast(std::string("Couldn't copy path: ") + SDL_GetError());
        return;
    }
    showToast("Path copied to clipboard");
}

void Player::playlistManagerAddNext()
{
#ifdef HAVE_FILEDIALOG
    queueTracksNext();
#else
    showToast("File chooser not available in this build");
#endif
}

void Player::playlistManagerAddEnd()
{
#ifdef HAVE_FILEDIALOG
    queueTracksEnd();
#else
    showToast("File chooser not available in this build");
#endif
}

void Player::playlistManagerAddUrlNext()
{
    showUrlDialog("Add URL Next", [this](const std::string& url) {
        queuePaths(QueueMode::AfterCurrent, {url});
    });
}

void Player::playlistManagerAddUrlEnd()
{
    showUrlDialog("Add URL To End", [this](const std::string& url) {
        queuePaths(QueueMode::AtEnd, {url});
    });
}

void Player::openUrl()
{
    showUrlDialog("Open URL", [this](const std::string& url) {
        openPathsReplacingPlaylist({url});
    });
}

void Player::playlistManagerLoad()
{
#ifdef HAVE_FILEDIALOG
    if (!playlist) {
        return;
    }
    std::vector<std::string> paths;
    {
        DialogFlagGuard dialog_guard;
        paths = PsyMP3::Core::FileDialog::openFiles(false, "Load playlist",
                                                    {"m3u", "m3u8", "pls", "xspf", "asx", "wax", "wvx"});
    }
    if (paths.empty()) {
        return;
    }
    // Expand the chosen .m3u/.m3u8 into its tracks (same path the startup/CLI and
    // the Open Tracks chooser use), then replace the playlist and play the first.
    std::vector<TagLib::String> sources{ TagLib::String(paths.front(), TagLib::String::UTF8) };
    std::vector<Playlist::Entry> entries = Playlist::resolveInlineSources(sources);
    if (entries.empty()) {
        showToast("Playlist is empty or could not be read");
        return;
    }
    playlist->clear();
    playlist->insertEntries(0, entries);
    playlist->setPosition(0);
    m_skip_attempts = 0;
    requestTrackLoad(playlist->getTrack(0));
    updateInfo();
#else
    showToast("File chooser not available in this build");
#endif
}

void Player::playlistManagerSave()
{
#ifdef HAVE_FILEDIALOG
    if (!playlist || playlist->entries() <= 0) {
        showToast("Nothing to save: the playlist is empty");
        return;
    }
    std::string path;
    {
        DialogFlagGuard dialog_guard;
        path = PsyMP3::Core::FileDialog::saveFile("Save playlist", "playlist.m3u8", {"m3u8", "m3u"});
    }
    if (path.empty()) {
        return;
    }
    playlist->savePlaylist(TagLib::String(path, TagLib::String::UTF8));
    showToast("Playlist saved");
#else
    showToast("File chooser not available in this build");
#endif
}

void Player::updateTaskbarPlayState()
{
#ifdef _WIN32
    if (system) {
        system->updateThumbBarPlayState(state == PlayerState::Playing);
    }
#endif
}

#ifdef _WIN32
// SDL3 replacement for the old SDL_SYSWMEVENT pump case. Called by SDL for
// native window messages on the main thread during event pumping. Native menu
// bar clicks arrive as WM_COMMAND (HIWORD(wParam)==0 for menus); taskbar
// thumbnail-toolbar clicks arrive as WM_COMMAND with HIWORD==THBN_CLICKED. The
// transport/menu handlers mostly enqueue user events, so calling them here is
// consistent with the previous deferred behavior. Return true to let SDL
// continue processing the message.
bool SDLCALL Player::win32MessageHook(void* userdata, MSG* msg)
{
    Player* self = static_cast<Player*>(userdata);
    if (self && msg) {
        if (msg->message == System::taskbarButtonCreatedMessage()) {
            // The taskbar button now exists (first show, or Explorer restarted)
            // -- (re)add the transport thumb buttons.
            if (self->system) {
                self->system->setupThumbBar();
                self->system->updateThumbBarPlayState(self->state == PlayerState::Playing);
            }
        } else if (msg->message == WM_COMMAND && HIWORD(msg->wParam) == THBN_CLICKED) {
            switch (LOWORD(msg->wParam)) {
                case PSYMP3_THUMB_PREV:      self->prevTrack(); break;
                case PSYMP3_THUMB_PLAYPAUSE: self->playPause(); break;
                case PSYMP3_THUMB_NEXT:      self->nextTrack(); break;
            }
        } else if (msg->message == WM_COMMAND && HIWORD(msg->wParam) == 0) {
            self->handleWin32MenuCommand(LOWORD(msg->wParam));
        }
    }
    return true;
}

void Player::installWin32Menu()
{
    SDL_Window* win = screen ? screen->getWindowHandle() : nullptr;
    if (!win) {
        return;
    }
    // SDL3: obtain the HWND from window properties (SDL_syswm.h is gone).
    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(win), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd) {
        return;
    }

    HMENU bar = CreateMenu();

    HMENU file = CreatePopupMenu();
    AppendMenuA(file, MF_STRING, IDM_FILE_INSERT,   "&Insert Track(s)\tI");
    AppendMenuA(file, MF_STRING, IDM_FILE_TEMPLOAD, "&Temp Load Track\tL");
    AppendMenuA(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuA(file, MF_STRING, IDM_FILE_EXIT,     "E&xit");
    AppendMenuA(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(file), "&File");

    HMENU settings = CreatePopupMenu();

    HMENU fft_menu = CreatePopupMenu();
    AppendMenuA(fft_menu, MF_STRING, IDM_FFT_FIRST + 0, "mat-og");
    AppendMenuA(fft_menu, MF_STRING, IDM_FFT_FIRST + 1, "vibe-1");
    AppendMenuA(fft_menu, MF_STRING, IDM_FFT_FIRST + 2, "neomat-in");
    AppendMenuA(fft_menu, MF_STRING, IDM_FFT_FIRST + 3, "neomat-out");
    AppendMenuA(settings, MF_POPUP, reinterpret_cast<UINT_PTR>(fft_menu), "FFT &Mode");

    HMENU delay_menu = CreatePopupMenu();
    // Lower decayfactor = slower fade = longer trail. Z=0.5 is the LONG delay,
    // C=2.0 is the SHORT one.
    AppendMenuA(delay_menu, MF_STRING, IDM_DELAY_FIRST + 0, "Long (Z)");
    AppendMenuA(delay_menu, MF_STRING, IDM_DELAY_FIRST + 1, "Normal (X)");
    AppendMenuA(delay_menu, MF_STRING, IDM_DELAY_FIRST + 2, "Short (C)");
    AppendMenuA(settings, MF_POPUP, reinterpret_cast<UINT_PTR>(delay_menu), "&Delay");

    HMENU intensity_menu = CreatePopupMenu();
    AppendMenuA(intensity_menu, MF_STRING, IDM_INTENSITY_FIRST + 0, "1");
    AppendMenuA(intensity_menu, MF_STRING, IDM_INTENSITY_FIRST + 1, "2");
    AppendMenuA(intensity_menu, MF_STRING, IDM_INTENSITY_FIRST + 2, "3");
    AppendMenuA(intensity_menu, MF_STRING, IDM_INTENSITY_FIRST + 3, "4");
    AppendMenuA(settings, MF_POPUP, reinterpret_cast<UINT_PTR>(intensity_menu), "&Intensity");

    AppendMenuA(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(settings), "&Settings");

    m_win32_fft_menu = fft_menu;
    m_win32_delay_menu = delay_menu;
    m_win32_intensity_menu = intensity_menu;

    SetMenu(hwnd, bar);
    // SDL3: SDL_SYSWMEVENT is gone; native window messages (WM_COMMAND) reach
    // us through a Windows message hook instead. Re-assert the client size so
    // the menu bar doesn't eat into the visualization area.
    SDL_SetWindowsMessageHook(win32MessageHook, this);
    screen->reapplyWindowSize();
    syncWin32MenuState();
}

void Player::handleWin32MenuCommand(unsigned int id)
{
    switch (id) {
        case IDM_FILE_INSERT:
#ifdef HAVE_FILEDIALOG
            queueTracksNext();
#endif
            break;
        case IDM_FILE_TEMPLOAD:
#ifdef HAVE_FILEDIALOG
            openTemporaryTrackDialog();
#endif
            break;
        case IDM_FILE_EXIT:
            synthesizeUserEvent(QUIT_APPLICATION, nullptr, nullptr);
            break;
        default:
            if (id >= IDM_FFT_FIRST && id < IDM_FFT_FIRST + 4) {
                static const FFTMode modes[] = { FFTMode::Original, FFTMode::Optimized,
                                                 FFTMode::NeomatIn, FFTMode::NeomatOut };
                setFFTMode(modes[id - IDM_FFT_FIRST]);
            } else if (id >= IDM_DELAY_FIRST && id < IDM_DELAY_FIRST + 3) {
                static const float delays[] = { 0.5f, 1.0f, 2.0f };
                setDelay(delays[id - IDM_DELAY_FIRST]);
            } else if (id >= IDM_INTENSITY_FIRST && id < IDM_INTENSITY_FIRST + 4) {
                setIntensity(static_cast<int>(id - IDM_INTENSITY_FIRST) + 1);
            }
            break;
    }
    syncWin32MenuState();
}

void Player::syncWin32MenuState()
{
    if (m_win32_fft_menu && fft) {
        unsigned int idx = 0;
        switch (fft->getFFTMode()) {
            case FFTMode::Original:  idx = 0; break;
            case FFTMode::Optimized: idx = 1; break;
            case FFTMode::NeomatIn:  idx = 2; break;
            case FFTMode::NeomatOut: idx = 3; break;
            default:                 idx = 0; break;
        }
        CheckMenuRadioItem(static_cast<HMENU>(m_win32_fft_menu),
                           IDM_FFT_FIRST, IDM_FFT_FIRST + 3, IDM_FFT_FIRST + idx, MF_BYCOMMAND);
    }
    if (m_win32_delay_menu) {
        unsigned int idx = (decayfactor <= 0.75f) ? 0 : (decayfactor >= 1.5f ? 2 : 1);
        CheckMenuRadioItem(static_cast<HMENU>(m_win32_delay_menu),
                           IDM_DELAY_FIRST, IDM_DELAY_FIRST + 2, IDM_DELAY_FIRST + idx, MF_BYCOMMAND);
    }
    if (m_win32_intensity_menu) {
        int idx = scalefactor - 1;
        if (idx < 0) idx = 0;
        if (idx > 3) idx = 3;
        CheckMenuRadioItem(static_cast<HMENU>(m_win32_intensity_menu),
                           IDM_INTENSITY_FIRST, IDM_INTENSITY_FIRST + 3,
                           IDM_INTENSITY_FIRST + static_cast<unsigned int>(idx), MF_BYCOMMAND);
    }
}
#endif // _WIN32

/**
 * @brief Returns whether the "Previous" navigation action is possible.
 *
 * Returns `false` if the playlist is empty. Otherwise, depends on
 * `m_loop_mode` and current position.
 *
 * @return `true` if going to the previous track is possible.
 */
bool Player::canGoPrevious() const {
    if (!playlist || playlist->entries() == 0) return false;

    if (m_loop_mode == LoopMode::All) return true;

    if (playlist->getPosition() > 0) return true;

    // At position 0, LoopMode::None.
    // Check if we can seek to 0 (restart).
    // This requires a stream.
    if (mutex) {
        std::lock_guard<std::mutex> lock(*mutex);
        return stream != nullptr;
    }

    return false;
}

/**
 * @brief Returns whether the "Next" navigation action is possible.
 *
 * Returns `false` if the playlist is empty. In `LoopMode::All`, always true.
 * In `LoopMode::None`, false when on the last track.
 *
 * @return `true` if moving to the next track is possible.
 */
bool Player::canGoNext() const {
    if (!playlist || playlist->entries() == 0) return false;

    if (m_loop_mode == LoopMode::All) return true;

    // LoopMode::None
    if (playlist->getPosition() < playlist->entries() - 1) return true;

    // At last track. Next stops playback.
    return false;
}



/**
 * @brief Stops playback completely.
 * Resets the stream and audio device.
 * @return `true` always.
 */
bool Player::stop(void) {
    // Cancel any in-flight PlayNow load so its completion does not resurrect
    // playback after we stop (and clear any queued supersede request). The
    // loader thread keeps running; the result is discarded on arrival.
    if (m_loading_track) {
        m_cancel_inflight_load = true;
    }
    // Nothing is to play now: give up any load, stalled or not.
    abortInflightLoad();
    m_pending_load_active = false;
    // A station's song stopped part-way still counts if heard long enough.
    scrobbleLiveTitleOnLeaving();
    state = PlayerState::Stopped;
    updateTaskbarPlayState();
    /*
     * A station that has stalled holds the decoder in a read: abort it first,
     * or taking the stream away below waits out the stall.
     */
    if (stream) {
        stream->abortIO();
    }
    // Safely signal to the audio thread that the stream is gone before we destroy it.
    if (audio) {
        audio->setStream(nullptr);
    }
    audio.reset(); // Destroy the audio object when stopping.
    stream = nullptr;
    m_next_stream.reset();
    m_next_stream_primed_samples.clear();
    m_next_stream_primed_eof = false;
    m_preload_failed = false;

    if (m_lyrics_widget) {
        m_lyrics_widget->clearLyrics();
    }

#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updatePlaybackStatus(PsyMP3::MPRIS::PlaybackStatus::Stopped);
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    publishMacNowPlaying(); // stopped: the system clears it
#endif
#ifdef _WIN32
    if (system) system->clearNowPlaying();
#endif
    // Clear Last.fm now playing status when stopping
    if (m_lastfm) {
        m_lastfm->unsetNowPlaying();
    }
    updateDiscordPresence();
    refreshMediaInfoWindow();
    refreshAlbumArt();
    return true;
}

/**
 * @brief Pauses playback.
 * If already playing, it pauses the audio output. Does nothing if stopped.
 * @return `true` if paused successfully, `false` if the player was stopped.
 */
bool Player::pause(void) {
    if (state != PlayerState::Stopped) {
        // Guard like play(): state can be Playing with audio == nullptr during a
        // failed track-swap recreate, where pressing Space would otherwise
        // dereference a null audio.
        if (audio) audio->play(false);
        state = PlayerState::Paused;
        updateTaskbarPlayState();
#ifdef HAVE_DBUS
        if (m_mpris_manager) {
            m_mpris_manager->updatePlaybackStatus(PsyMP3::MPRIS::PlaybackStatus::Paused);
        }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
        publishMacNowPlaying();
#endif
        // Clear Last.fm now playing status when pausing
        if (m_lastfm) {
            m_lastfm->unsetNowPlaying();
        }
        updateDiscordPresence();
        return true;
    } else {
        return false;
    }
}

/**
 * @brief Starts or resumes playback.
 * @return `true` always.
 */
bool Player::play(void) {
    // If we are stopped, we can't just play. A track must be loaded first.
    // The track loading process will call play() again once it's ready.
    if (state == PlayerState::Stopped) {
        if (playlist && playlist->entries() > 0) {
            // Request the current track. If it's the same, it will just restart.
            requestTrackLoad(playlist->getTrack(playlist->getPosition()));
        }
    } else { // Paused or already Playing
        PlayerState previous_state = state;
        if (audio) audio->play(true);
        state = PlayerState::Playing;
        updateTaskbarPlayState();
#ifdef HAVE_DBUS
        if (m_mpris_manager) {
            m_mpris_manager->updatePlaybackStatus(PsyMP3::MPRIS::PlaybackStatus::Playing);
        }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
        publishMacNowPlaying();
#endif
        // Re-set Last.fm now playing status when resuming from pause
        if (previous_state == PlayerState::Paused && m_lastfm) {
            submitNowPlaying();
        }
    }
    return true;
}

/**
 * @brief Toggles between play and pause states.
 * @return `true` always.
 */
bool Player::playPause(void) {
    if (state == PlayerState::Playing) {
        pause();
    } else {
        // This handles both Stopped and Paused states correctly.
        play();
    }
    return true;
}

/**
 * @brief Seeks the current stream to a specific position.
 * This is a thread-safe operation that locks the player mutex.
 * @param pos The target position in milliseconds.
 */
void Player::seekTo(unsigned long pos)
{
    seekToInternal(pos, true);
}

void Player::seekToInternal(unsigned long pos, bool monitor_seek_errors)
{
    std::lock_guard<std::mutex> lock(*mutex);
    /*
     * Internet radio plays from where it is. Every way of seeking (bar,
     * arrow keys, R, Restart Track, Previous at the start of the playlist,
     * MPRIS) comes through here, so it is refused here -- for a live stream,
     * not for any track that merely reports no length.
     */
    if (stream && stream->isLive()) {
        Debug::log("player", "Player::seekTo: a live stream; not seeking");
        return;
    }
    if (stream) {
        const unsigned long previous_pos_ms = stream->getPosition();
        const unsigned long total_len_ms = stream->getLength();

        if (audio) {
            audio->resetBuffer();
            // Widen before multiplying: pos is unsigned long (32-bit on LLP64
            // Windows and ILP32 targets), so pos*rate wraps past ~97 s at
            // 44.1 kHz and corrupts the samples-played counter that drives the
            // position readout. Match the uint64_t pattern used below.
            audio->setSamplesPlayed((static_cast<uint64_t>(pos) * audio->getRate()) / 1000);
        }
        stream->seekTo(pos);

        if (monitor_seek_errors) {
            const unsigned long actual_pos_ms = stream->getPosition();
            const bool stream_eof = stream->eof();
            const bool audio_finished = audio ? audio->isFinished() : false;

            if (seekUnexpectedlyJumpedToStart(pos, actual_pos_ms)) {
                logSeekErrorEvent(stream,
                                  "seek_reset_to_start",
                                  pos,
                                  actual_pos_ms,
                                  previous_pos_ms,
                                  total_len_ms,
                                  stream_eof,
                                  audio_finished);
            }

            if (!seekWouldNaturallyEndTrack(pos, total_len_ms) &&
                (stream_eof || audio_finished)) {
                logSeekErrorEvent(stream,
                                  "seek_premature_end",
                                  pos,
                                  actual_pos_ms,
                                  previous_pos_ms,
                                  total_len_ms,
                                  stream_eof,
                                  audio_finished);
            }
        }
        
#ifdef HAVE_DBUS
        // Notify MPRIS about the seek operation (convert ms to microseconds)
        if (m_mpris_manager) {
            m_mpris_manager->notifySeeked(static_cast<uint64_t>(pos) * 1000);
        }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
        publishMacNowPlaying(); // the new position
#endif
        // Re-anchor the Discord progress bar to the new position.
        updateDiscordPresence();
    }
}

/**
 * @brief Checks if the current stream supports seeking.
 * This is a thread-safe operation.
 * @return true if seeking is supported, false otherwise.
 */
bool Player::canSeek() const
{
    std::lock_guard<std::mutex> lock(*mutex);
    return stream && stream->canSeek();
}



/**
 * @brief Updates the text of all on-screen labels.
 * This function centralizes the logic for displaying track metadata, error messages,
 * and player settings. It is called whenever the player's state changes.
 * @param is_loading `true` to display a "Loading..." state.
 * @param error_msg A string to display if an error has occurred.
 */
void Player::updateInfo(bool is_loading, const TagLib::String& error_msg)
{
    if (is_loading) {
        m_labels.at("artist")->setText("Artist: Loading...");
        m_labels.at("title")->setText("Title: Loading...");
        m_labels.at("album")->setText("Album: Loading...");
        m_labels.at("position")->setText("Position: --:--.-- / --:--.--");
        screen->SetCaption(TagLib::String("PsyMP3 ") + PSYMP3_VERSION + " -:[ Loading... ]:-", TagLib::String("PsyMP3 ") + PSYMP3_VERSION);
    } else if (!error_msg.isEmpty()) {
        m_labels.at("artist")->setText("Artist: N/A");
        m_labels.at("title")->setText("Title: Error: " + error_msg);
        m_labels.at("album")->setText("Album: N/A");
        m_labels.at("playlist")->setText("Playlist: N/A");
        m_labels.at("position")->setText("Position: --:--.-- / --:--.--");
        // Same Latin-1-reinterpretation trap as the now-playing caption.
        screen->SetCaption(TagLib::String("PsyMP3 " PSYMP3_VERSION " -:[ Error: ") + error_msg + " ]:-", "PsyMP3 " PSYMP3_VERSION);
    } else if (stream) {
        m_labels.at("artist")->setText("Artist: " + stream->getArtist());
        m_labels.at("title")->setText("Title: " + stream->getTitle());
        m_labels.at("album")->setText("Album: " + stream->getAlbum());
        m_labels.at("playlist")->setText("Playlist: " + convertInt(playlist->getPosition() + 1) + "/" + convertInt(playlist->entries()));
    } else {
        // Default empty state
        m_labels.at("artist")->setText("Artist: ");
        m_labels.at("title")->setText("Title: ");
        m_labels.at("album")->setText("Album: ");
        m_labels.at("playlist")->setText("Playlist: 0/0");
        m_labels.at("position")->setText("Position: --:--.-- / --:--.--");
        screen->SetCaption((std::string) "PsyMP3 " PSYMP3_VERSION + " -:[ not playing ]:-", "PsyMP3 " PSYMP3_VERSION);
    }

    // These are always updated based on player settings, not track info
    applyDebugLabels();

#ifdef _WIN32
    // Keep the native menu's radio checks in sync with keyboard-driven changes
    // (F, Z/X/C, 1-4 all route through updateInfo()).
    syncWin32MenuState();
#endif
}


/**
 * @brief Renders the overlay elements (pause indicator, seek indicators, windows) to the screen's surface.
 * @param current_stream The current stream pointer.
 * @param current_pos_ms The current playback position in milliseconds.
 */
void Player::renderOverlay(Stream* current_stream, unsigned long current_pos_ms)
{
    // Update lyrics widget with current playback position
    if (m_lyrics_widget) {
        m_lyrics_widget->updatePosition(static_cast<unsigned int>(current_pos_ms));
    }

    // The pause indicator: "PAUSED" in a bubble like the toasts' and the
    // lyrics' (a dark rounded box with a lighter one-pixel edge, so the word
    // reads over a bright spectrum or a cover as well as over black), fading
    // in and out as a toast does: linearly, over the toast's own times, to
    // the toast's opacity.
    float pause_opacity = 0.0f;
    {
        const bool want_shown = (state == PlayerState::Paused);
        const Uint32 now = SDL_GetTicks();
        auto opacity_at = [this](Uint32 t) {
            const float duration = static_cast<float>(
                m_pause_shown ? ToastWidget::FADE_IN_MS : ToastWidget::FADE_OUT_MS);
            const float moved = static_cast<float>(t - m_pause_fade_start_ms) / duration;
            return std::clamp(m_pause_fade_anchor + (m_pause_shown ? moved : -moved), 0.0f, 1.0f);
        };
        if (want_shown != m_pause_shown) {
            // Start from wherever the fade has got to, so that unpausing
            // during the fade-in fades out from there, not from full.
            m_pause_fade_anchor = opacity_at(now);
            m_pause_fade_start_ms = now;
            m_pause_shown = want_shown;
        }
        const float opacity = opacity_at(now);
        m_pause_fading = opacity != (m_pause_shown ? 1.0f : 0.0f);

        if (opacity > 0.0f && !m_pause_bubble && m_large_font) {
            constexpr int kPadX = 18;
            constexpr int kPadY = 10;
            constexpr int kRadius = 8;
            constexpr uint8_t kFill = 50; // the bubble's inside, as the toasts'
            // RenderLCD's glyphs come blended into an opaque background, so
            // that background has to be the bubble's own fill. (A Label
            // defaults to black, which showed as a black box round the word.)
            auto text = m_large_font->RenderLCD(TagLib::String("PAUSED"), 255, 255, 255,
                                                kFill, kFill, kFill);
            if (text) {
                const int bubble_w = text->width() + kPadX * 2;
                const int bubble_h = text->height() + kPadY * 2;
                m_pause_bubble = std::make_unique<Surface>(bubble_w, bubble_h, true);
                m_pause_bubble->FillRect(m_pause_bubble->MapRGBA(0, 0, 0, 0));
                m_pause_bubble->roundedBoxRGBA(0, 0, bubble_w - 1, bubble_h - 1, kRadius,
                                               100, 100, 100, 255);
                m_pause_bubble->roundedBoxRGBA(1, 1, bubble_w - 2, bubble_h - 2, kRadius - 1,
                                               kFill, kFill, kFill, 255);
                m_pause_bubble->Blit(*text, Rect(kPadX, kPadY, text->width(), text->height()));
            }
        }
        pause_opacity = opacity;
    }
    if (m_pause_bubble && pause_opacity != m_pause_drawn_opacity) {
        Widget::addDamage(pauseBubbleRect());
        m_pause_drawn_opacity = pause_opacity;
    }

    /*
     * Compose only the part of the frame where something changed (see
     * Widget::addDamage()), clipping all drawing to it; the rest of the
     * frame is as it was last time. Damage reported while composing goes
     * to the next frame.
     */
    // Toasts that finish or move on in their fade report it now, not mid-frame.
    ApplicationWidget::getInstance().updateWindows();
    // PSYMP3_FULL_FRAMES=1 composes every frame whole, as before damage tracking.
    static const bool full_frames = [] {
        const char* value = SDL_getenv("PSYMP3_FULL_FRAMES");
        return value && *value && *value != '0';
    }();
    if (full_frames) {
        Widget::damageAll();
    }
    const Rect whole(0, 0, screen->width(), screen->height());
    Rect area(0, 0, 0, 0);
    if (Widget::takeDamage(area)) {
        area = area.intersection(whole);
    }
    SDL_Surface* frame = screen->getHandle();
    const SDL_Rect clip{area.x(), area.y(), area.width(), area.height()};
    SDL_SetSurfaceClipRect(frame, &clip);
    composeFrame(pause_opacity);

    /*
     * PSYMP3_DAMAGE_CHECK=1: compose the whole frame again over the partly
     * composed one and log where they differ outside the damaged area,
     * which is where something changed without reporting damage. (Inside
     * it, anything that moves with time, such as scrolling text, may move
     * between the two passes.)
     */
    static const bool check_damage = [] {
        const char* value = SDL_getenv("PSYMP3_DAMAGE_CHECK");
        return value && *value && *value != '0';
    }();
    if (check_damage && frame) {
        const size_t bytes = static_cast<size_t>(frame->pitch) * frame->h;
        std::vector<uint8_t> partial(static_cast<const uint8_t*>(frame->pixels),
                                     static_cast<const uint8_t*>(frame->pixels) + bytes);
        SDL_SetSurfaceClipRect(frame, nullptr);
        composeFrame(pause_opacity);
        int left = frame->w, top = frame->h, right = -1, bottom = -1;
        const int bpp = SDL_BYTESPERPIXEL(frame->format);
        for (int y = 0; y < frame->h; ++y) {
            const uint8_t* a = partial.data() + static_cast<size_t>(y) * frame->pitch;
            const uint8_t* b = static_cast<const uint8_t*>(frame->pixels) + static_cast<size_t>(y) * frame->pitch;
            for (int x = 0; x < frame->w; ++x) {
                if (area.contains(static_cast<int16_t>(x), static_cast<int16_t>(y))) {
                    continue;
                }
                if (std::memcmp(a + x * bpp, b + x * bpp, bpp) != 0) {
                    left = std::min(left, x);
                    right = std::max(right, x);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y);
                }
            }
        }
        if (right >= 0) {
            Debug::log("damage", "Undamaged change at " + std::to_string(left) + "," +
                       std::to_string(top) + " " + std::to_string(right - left + 1) + "x" +
                       std::to_string(bottom - top + 1) + "; damaged area was " +
                       std::to_string(area.x()) + "," + std::to_string(area.y()) + " " +
                       std::to_string(area.width()) + "x" + std::to_string(area.height()));
        }
        area = whole;
    }
    SDL_SetSurfaceClipRect(frame, nullptr);
    Debug::log("damage", "Composed " + std::to_string(area.x()) + "," + std::to_string(area.y()) +
               " " + std::to_string(area.width()) + "x" + std::to_string(area.height()));
    screen->markChanged(area);
}

/**
 * @brief Where the pause bubble sits: centred in the FFT area (0,0 to 640,354).
 * @return The bubble's rectangle, or an empty one before it is made.
 */
Rect Player::pauseBubbleRect() const
{
    if (!m_pause_bubble) {
        return Rect(0, 0, 0, 0);
    }
    const int w = m_pause_bubble->width();
    const int h = m_pause_bubble->height();
    return Rect((640 - w) / 2, (354 - h) / 2, w, h);
}

void Player::composeFrame(float pause_opacity)
{
    // Render the main widget tree
    if (m_ui_root) {
        m_ui_root->BlitTo(*screen);
    }

    if (pause_opacity > 0.0f && m_pause_bubble) {
        // 0.85 is the toast's own peak opacity (ToastWidget's
        // TransparentWindowWidget base).
        const float alpha = 0.85f * pause_opacity * 255.0f;
        m_pause_bubble->SetAlpha(static_cast<uint8_t>(std::clamp(alpha, 1.0f, 254.0f)));
        screen->Blit(*m_pause_bubble, pauseBubbleRect());
    }

    // Render floating windows (test windows, equalizer)
    renderWindows();

    // An open combo box list floats over every window, unclipped by its own.
    ComboBoxWidget::blitOpenList(*screen);

    // Always-on-top windows (toasts and the menu bar) are drawn in the
    // m_ui_root pass (before renderWindows), so re-blit them here — otherwise a
    // toast or an open dropdown would be hidden behind a floating window such as
    // the equalizer.
    ApplicationWidget::getInstance().blitTopWindows(*screen);

    // An open menu goes over everything, the menu bar included: a menu bar's
    // drop-down (not clipped by its window), then a context menu.
    ContextMenuWidget::setScreenSize(screen->width(), screen->height());
    ContextMenuWidget::setDefaultFont(font.get());
    MenuBarWidget::blitOpenMenu(*screen);
    ContextMenuWidget::blitOpenMenu(*screen);
}

/**
 * @brief Updates all dynamic state (stream position, lyrics, MPRIS, preloading) for one GUI frame.
 *
 * Called within `updateGUI()` while the player mutex is held. Copies position
 * and metadata from the stream, triggers preloading when near the end of the
 * track, feeds the FFT widget, and updates MPRIS position and Last.fm status.
 *
 * @param current_stream  Reference to the current stream pointer (updated in place).
 * @param current_pos_ms  Reference to the current position in ms (updated in place).
 * @param total_len_ms    Reference to the total length in ms (updated in place).
 * @param artist          Reference to the artist string (updated in place).
 * @param title           Reference to the title string (updated in place).
 */
void Player::updateState(Stream*& current_stream, unsigned long& current_pos_ms, unsigned long& total_len_ms, TagLib::String& artist, TagLib::String& title)
{
    // Don't clear the screen's surface - widgets will draw their own backgrounds

    // Copy data from stream object while locked
    if (audio && audio->getCurrentStream()) {
        current_stream = audio->getCurrentStream(); // Assign here
        // During a keyboard seek, we use our manually-controlled position for
        // instant visual feedback. Otherwise, get the position from the stream.
        if (m_seek_direction != 0) {
            current_pos_ms = m_seek_position_ms;
        } else {
            if (audio && audio->getRate() > 0) {
                current_pos_ms = (audio->getSamplesPlayed() * 1000) / audio->getRate();
            } else {
                // getRate() is 0 when audio setup failed (e.g. no audio backend).
                current_pos_ms = 0;
            }
            Debug::log("player", "Player: User visible position=", current_pos_ms, "ms, total_len=", current_stream->getLength(), "ms");
        }
        total_len_ms = current_stream->getLength();
        artist = current_stream->getArtist();
        title = current_stream->getTitle();

        // A live stream announced a new title; it is handled once the mutex
        // is released (updateGUI), as the handler reaches MPRIS and Discord.
        if (current_stream->isLive()) {
            const uint64_t generation = current_stream->getMetadataGeneration();
            if (generation != m_seen_meta_generation) {
                m_seen_meta_generation = generation;
                m_stream_title_changed = true;
            }
            const uint64_t art_generation = current_stream->getArtworkGeneration();
            if (art_generation != m_seen_art_generation) {
                m_seen_art_generation = art_generation;
                m_stream_art_changed = true;
            }
        }

        // Check if we should scrobble this track (only check every 30 seconds to avoid spam)
        if (state == PlayerState::Playing) {
            static Uint32 last_scrobble_check = 0;
            Uint32 current_time = SDL_GetTicks();
            if (current_time - last_scrobble_check > 30000) { // Check every 30 seconds
                checkScrobbling();
                last_scrobble_check = current_time;
            }
        }

        // Trigger preloading when near the end of the track (last 10 seconds).
        // Gate on the same end-of-playlist rule nextTrack() uses (loop-mode and
        // shuffle aware) rather than the raw sequential index test: under
        // shuffle, getPosition() is the playlist index and says nothing about
        // position in shuffle order, so the old test let the last shuffle track
        // preload a wrapped pick and loop forever under LoopMode::None. When
        // advancing would wrap and we are not looping the whole playlist, skip
        // preloading so track-end routes through nextTrack()'s stop logic.
        const bool may_advance = playlist &&
            (m_loop_mode == LoopMode::All || !playlist->advanceWouldWrap(1));
        if (!m_next_stream && !m_preloading_track && !m_preload_failed && total_len_ms > 0 &&
            (total_len_ms - current_pos_ms) < 10000 && playlist && may_advance) {

            // Look ahead for sequences of short tracks and automatically chain
            // them. This scan walks sequential playlist indices, which only
            // matches play order when NOT shuffling; under shuffle it would
            // chain the wrong files and desync the cursor, so restrict it to
            // sequential playback and let shuffle use the shuffle-aware
            // peekNext() single-track preload below.
            std::vector<TagLib::String> short_track_chain;
            long current_playlist_pos = playlist->getPosition();
            long look_ahead_pos = current_playlist_pos + 1;

            // Scan ahead for consecutive short tracks (< 10 seconds each)
            while (!playlist->isShuffle() && look_ahead_pos < playlist->entries()) {
                TagLib::String candidate_path = playlist->getTrack(look_ahead_pos);
                if (candidate_path.isEmpty()) break;
                
                // Use cached track metadata instead of blocking MediaFile::open()
                std::optional<Playlist::TrackInfo> track_info = playlist->getTrackInfo(look_ahead_pos);
                if (track_info) {
                    long track_length = static_cast<long>(track_info->length_seconds) * 1000; // Convert seconds to milliseconds
                    if (track_length > 0 && track_length < 10000) {
                        // Track is short, add to chain
                        short_track_chain.push_back(candidate_path);
                        look_ahead_pos++;
                    } else if (track_length > 0) {
                        // Found a normal-length track - include it to complete the transition
                        short_track_chain.push_back(candidate_path);
                        break;
                    } else {
                        // Unknown length (cached metadata may be unavailable), stop scanning to be safe
                        break;
                    }
                } else {
                    // No track info available, stop scanning to be safe
                    break;
                }
            }

            if (short_track_chain.size() >= 2) {
                // Use ChainedStream for sequences of 2+ tracks
                Debug::log("playlist", "Detected sequence of ", short_track_chain.size(),
                          " tracks for chaining, starting with: ",
                          short_track_chain[0].to8Bit(true));
                requestChainedStreamLoad(short_track_chain);
            } else {
                // Single track or no short tracks found, use normal preloading
                TagLib::String next_path = playlist->peekNext();
                if (!next_path.isEmpty()) {
                    Debug::log("loader", "Preloading next track for seamless transition: ", next_path.to8Bit(true));
                    requestTrackPreload(next_path);
                }
            }
        }

        // Update spectrum data in the widget - it will render itself via the
        // widget tree, while it can be seen (see spectrumShown()).
        if (m_spectrum_widget && audio && spectrumShown()) {
            std::lock_guard<std::mutex> fft_lock(audio->getFFTMutex());
            float *spectrum = fft->getFFT();
            // Use 320 bands like the original renderSpectrum (first 320 of 512 FFT values)
            // Pass live scalefactor and decayfactor values so keypress changes propagate.
            // The fade is applied once per rendered frame, so at higher redraw
            // rates it would decay faster in real time. Scale its strength by
            // 30/target_fps (full at 30 FPS, half at 60, quarter at 120) so the
            // trail decays at the same wall-clock rate regardless of Target FPS.
            // Unlimited FPS (target 0) has no fixed cadence to scale by, so the
            // strength is derived from measured wall-clock time instead, spent
            // in >=16ms chunks: a per-frame value at very high frame rates
            // would truncate to zero in the widget's 8-bit fade alpha and the
            // trail would never decay.
            float fade_decay;
            if (m_target_fps == 0) {
                Uint32 now = SDL_GetTicks();
                if (m_unlimited_fade_last_ms == 0) m_unlimited_fade_last_ms = now;
                Uint32 elapsed_ms = now - m_unlimited_fade_last_ms;
                if (elapsed_ms >= 16) {
                    // Capped at 4.0 so the widget's 255*(decay/4) alpha cannot
                    // overflow 8 bits after a long stall.
                    fade_decay = std::min(4.0f, decayfactor * (static_cast<float>(elapsed_ms) * (30.0f / 1000.0f)));
                    m_unlimited_fade_last_ms = now;
                } else {
                    fade_decay = 0.0f; // keep accumulating, no fade this frame
                }
            } else {
                fade_decay = decayfactor * (30.0f / static_cast<float>(m_target_fps));
            }
            m_spectrum_widget->updateSpectrum(spectrum, PsyMP3::Core::SpectrumConfig::NumBands, scalefactor, fade_decay);
        }

    }
}

/**
 * @brief Main GUI update function, called periodically from the event loop.
 * Orchestrates state updates and UI thread rendering.
 * @return true if the current track has finished, false otherwise.
 */
bool Player::updateGUI()
{
    // Coalesce GUI iterations: AppLoopTimer (the 33ms SDL timer) skips queuing a
    // new RUN_GUI_ITERATION while one is already being rendered, preventing the
    // event queue from backlogging when a frame takes longer than the period.
    // RAII so the flag is always cleared, even on an early return/exception.
    Player::guiRunning = true;
    struct GuiRunningResetter { ~GuiRunningResetter() { Player::guiRunning = false; } } gui_running_resetter;

    /*
     * A minimized, hidden or covered window is not drawn and computes no
     * spectrum. Showing it again is a window event, which composes the
     * whole next frame.
     */
    {
        const SDL_WindowFlags flags = screen && screen->getWindowHandle()
            ? SDL_GetWindowFlags(screen->getWindowHandle()) : 0;
        const bool hidden = (flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)) != 0;
        if (hidden != m_window_hidden) {
            m_window_hidden = hidden;
            applySpectrumFeed();
            Widget::damageAll();
        }
    }

    Stream* current_stream = nullptr;
    unsigned long current_pos_ms = 0;
    unsigned long total_len_ms = 0;
    TagLib::String artist = "";
    TagLib::String title = "";

    {
        std::lock_guard<std::mutex> lock(*mutex);
        updateState(current_stream, current_pos_ms, total_len_ms, artist, title);
    }
    if (m_stream_title_changed) {
        m_stream_title_changed = false;
        onStreamTitleChanged();
    }
    if (m_stream_art_changed) {
        m_stream_art_changed = false;
        onStreamArtworkChanged();
    }

    /*
     * A held button scrolls lists, steps scrollbars and drags with no event
     * to say so while the pointer is still, so compose the whole frame then.
     */
    if (SDL_GetMouseState(nullptr, nullptr) != 0) {
        Widget::damageAll();
    }

    // Render the overlay and widget tree regardless of stream state so
    // labels, test windows, and other UI remain visible when playback is
    // idle or between tracks.
    bool animating = false;
    if (!m_window_hidden) {
        renderOverlay(current_stream, current_pos_ms);
        // Damage reported while composing comes from what moves with time.
        animating = Widget::hasDamage();
    }

    // Now use the copied data for stream-specific integration, outside the lock.
    if(current_stream) {
#ifdef HAVE_DBUS
        // Update MPRIS position (outside of Player mutex to avoid deadlocks)
        if (m_mpris_manager && state == PlayerState::Playing) {
            // Update position periodically (convert ms to microseconds)
            static Uint32 last_position_update = 0;
            Uint32 current_time = SDL_GetTicks();
            if (current_time - last_position_update > 1000) { // Update every second
                m_mpris_manager->updatePosition(static_cast<uint64_t>(current_pos_ms) * 1000);
                last_position_update = current_time;
            }
        }
#endif
    }
    // Keep the Repeat/Shuffle indicators in sync (no-op when unchanged).
    if (m_playback_indicators) {
        m_playback_indicators->setState(m_loop_mode.load(), getShuffle(), m_power_saver);
    }

    /*
     * Power Saver refreshes the position label and the bar every
     * kPowerSaverPositionMs. A new stream, a held seek key and a drag on the
     * bar still show at once.
     */
    const Uint32 position_now_ms = SDL_GetTicks();
    const bool refresh_position = !m_power_saver || m_is_dragging || m_seek_direction != 0
        || current_stream != m_position_shown_stream
        || position_now_ms - m_position_shown_ms >= kPowerSaverPositionMs;
    if (refresh_position) {
        m_position_shown_ms = position_now_ms;
        m_position_shown_stream = current_stream;
    }

    // Now use the copied data for rendering, outside the lock.
    if (current_stream && refresh_position) {
        // A track with no length (internet radio) shows how long it has
        // played, and dashes for the length it does not have.
        // Power Saver shows whole seconds, so the text changes once a second.
        const bool hundredths = !m_power_saver;
        auto time_text = [hundredths](unsigned long ms) {
            std::string text = convertInt(ms / 60000) + ":" + convertInt((ms / 1000) % 60, 2);
            if (hundredths) {
                text += "." + convertInt((ms / 10) % 100, 2);
            }
            return text;
        };
        const std::string length_text = total_len_ms == 0
            ? std::string(hundredths ? "--:--.--" : "--:--")
            : time_text(total_len_ms);
        m_labels.at("position")->setText("Position: " + time_text(current_pos_ms)
                                + "/" + length_text);
        // Stay in TagLib::String space: round-tripping through std::string
        // invoked TagLib's implicit Latin-1 constructor on UTF-8 bytes, so
        // every multi-byte character became mojibake in the titlebar.
        screen->SetCaption(TagLib::String("PsyMP3 " PSYMP3_VERSION " -:[ ") + artist +
                        " ]:- -- -:[ " + title + " ]:-", "PsyMP3 " PSYMP3_VERSION);
    } else if (!current_stream) {
        m_labels.at("position")->setText("Position: -:--.-- / -:--.--");
        screen->SetCaption((std::string) "PsyMP3 " PSYMP3_VERSION + " -:[ not playing ]:-", "PsyMP3 " PSYMP3_VERSION);
    }
    
    // Progress bar frame and fill are now handled by ProgressBarFrameWidget hierarchy

    // --- Continuous Keyboard Seeking ---
    // An arrow held as a live stream began: drop the scrub, which it cannot do.
    if (m_seek_direction != 0 && stream && stream->isLive()) {
        m_seek_direction = 0;
    }
    if (m_seek_direction != 0 && stream && !m_is_dragging) {
        // Continuous seek while an arrow key is held. Advance the target by
        // wall-clock time (~8s of audio per real second held) so the scrub speed
        // doesn't depend on frame rate, and throttle the actual (expensive) seek
        // so we don't hammer the demuxer with a full seek every frame — that
        // repeated re-seeking is what made FLAC seeks fail (and restart) so often.
        const uint32_t now = SDL_GetTicks();
        if (m_seek_last_tick_ms == 0) {
            m_seek_last_tick_ms = now;
        }
        const uint32_t dt = now - m_seek_last_tick_ms;
        m_seek_last_tick_ms = now;
        const long long delta_ms = (8000LL * dt) / 1000; // 8000 ms audio / 1000 ms real

        if (m_seek_direction == 1) { // backwards
            long long signed_pos = static_cast<long long>(m_seek_position_ms) - delta_ms;
            m_seek_position_ms = (signed_pos < 0) ? 0 : static_cast<unsigned long>(signed_pos);
        } else if (m_seek_direction == 2) { // forwards
            m_seek_position_ms += delta_ms;
            if (total_len_ms > 0 && m_seek_position_ms > total_len_ms) {
                m_seek_position_ms = total_len_ms;
            }
        }
        current_pos_ms = m_seek_position_ms; // instant visual feedback every frame

        // Throttle: issue an actual seek at most ~every 100 ms; the final commit
        // to the exact target happens on key release (handleKeyUp).
        if (now - m_seek_last_exec_ms >= 100) {
            m_seek_last_exec_ms = now;
            seekTo(m_seek_position_ms);
        }
    }

    // Update progress bar widget
    if (m_progress_widget && refresh_position) {
        /*
         * Internet radio: the bar is drawn full and cannot be seeked. A drag
         * that was under way when it began is dropped.
         */
        const bool indefinite = current_stream && current_stream->isLive();
        m_progress_widget->setSeekable(!indefinite);
        if (indefinite) {
            m_is_dragging = false;
            m_progress_widget->setProgress(1.0);
        } else if (total_len_ms > 0) {
            unsigned long display_position_ms = m_is_dragging ? m_drag_position_ms : current_pos_ms;
            double progress = static_cast<double>(display_position_ms) / static_cast<double>(total_len_ms);
            if (m_is_dragging) {
                m_progress_widget->setDragProgress(progress);
            } else {
                m_progress_widget->setProgress(progress);
            }
        } else {
            // No track loaded, set progress to 0
            m_progress_widget->setProgress(0.0);
        }
    }

    /*
     * renderOverlay() composed the frame straight into the screen's own
     * surface, which keeps its pixels from one frame to the next as the
     * widgets that erase their previous area expect.
     */
    if (!m_window_hidden) {
        screen->Flip();
    }
    updateFramePacing(animating, current_pos_ms, total_len_ms);

    // Measured redraw rate: tally flips and recompute once per second. Only the
    // GUI thread runs updateGUI, so plain statics are race-free here.
    {
        static Uint32 fps_window_start = 0;
        static int    fps_frame_count = 0;
        Uint32 now = SDL_GetTicks();
        if (fps_window_start == 0) fps_window_start = now;
        ++fps_frame_count;
        Uint32 elapsed = now - fps_window_start;
        if (elapsed >= 1000) {
            int fps = static_cast<int>(fps_frame_count * 1000.0 / elapsed + 0.5);
            auto it = m_labels.find("fps");
            if (it != m_labels.end() && m_show_debug)
                it->second->setText("FPS: " + std::to_string(fps));
            fps_window_start = now;
            fps_frame_count = 0;
        }
    }

    // and if end of stream...
    // Do not signal end-of-track if we are in the middle of loading a new one.
    if (m_loading_track || m_preloading_track) {
        return false;
    }
    return audio ? audio->isFinished() : false;
}

// ---- Named player actions (shared by key shortcuts and the menu bar) -------

void Player::volumeUp()   { setVolume(getVolume() + 0.05); }
void Player::volumeDown() { setVolume(getVolume() - 0.05); }

bool Player::spectrumLockedByPowerSaver()
{
    if (!m_power_saver) {
        return false;
    }
    // Power Saver draws no spectrum; its keys say why they do nothing.
    showToast("Spectrum: Off (Power Saver)");
    return true;
}

void Player::setIntensity(int factor)
{
    if (spectrumLockedByPowerSaver()) {
        return;
    }
    scalefactor = factor;
    updateInfo();
}

void Player::setDelay(float factor)
{
    if (spectrumLockedByPowerSaver()) {
        return;
    }
    decayfactor = factor;
    updateInfo();
}

void Player::setFFTMode(FFTMode mode)
{
    if (spectrumLockedByPowerSaver()) {
        return;
    }
    fft->setFFTMode(mode);
    showToast("FFT Mode: " + fft->getFFTModeName());
    updateInfo();
}

void Player::applyTargetFps(int fps)
{
    if (fps < 0) fps = 0; // 0 = unlimited
    if (fps > 1000) fps = 1000;
    m_target_fps = fps;
    applyFrameRate();
}

void Player::applyFrameRate()
{
    const bool was_unlimited = s_unlimited_fps.load(std::memory_order_relaxed);
    const Uint32 was_period = s_app_loop_interval_ms.load(std::memory_order_relaxed);
    const int fps = m_power_saver ? kPowerSaverFps : m_target_fps;
    if (m_frame_idle) {
        s_unlimited_fps.store(false, std::memory_order_relaxed);
        s_app_loop_interval_ms.store(kIdleFrameMs, std::memory_order_relaxed);
    } else if (fps == 0) {
        // Unlimited: the GUI loop drives itself (see handleRunGuiIterationEvent);
        // the timer only runs the restart watchdog, so slow it to that cadence.
        m_unlimited_fade_last_ms = 0; // re-prime the measured-time fade
        s_app_loop_interval_ms.store(kUnlimitedWatchdogMs, std::memory_order_relaxed);
        s_unlimited_fps.store(true, std::memory_order_relaxed);
    } else {
        s_unlimited_fps.store(false, std::memory_order_relaxed);
        // Round the period so e.g. 60 FPS -> 17ms (16.67 rounded), 120 -> 8ms.
        Uint32 period = static_cast<Uint32>((1000 + fps / 2) / fps);
        if (period < 1) period = 1;
        s_app_loop_interval_ms.store(period, std::memory_order_relaxed);
    }

    // Before the event loop starts (loadSettings), the timer picks this up itself.
    if (!m_app_loop_timer_id) {
        return;
    }
    const bool unlimited = s_unlimited_fps.load(std::memory_order_relaxed);
    if (unlimited && !was_unlimited) {
        // Start the self-driving chain now; the watchdog would take up to
        // kUnlimitedWatchdogMs.
        synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
    }
    if (s_app_loop_interval_ms.load(std::memory_order_relaxed) != was_period) {
        /*
         * Restart the timer, so the new period counts from now, not from the
         * end of a wait of up to kIdleFrameMs at the old one.
         */
        SDL_RemoveTimer(m_app_loop_timer_id);
        m_app_loop_timer_id = SDL_AddTimer(s_app_loop_interval_ms.load(), Player::AppLoopTimer, nullptr);
    }
}

void Player::setTargetFps(int fps)
{
    applyTargetFps(fps);
    if (m_target_fps == 0) {
        showToast("Target FPS: Unlimited");
    } else {
        showToast("Target FPS: " + std::to_string(m_target_fps));
    }
    saveSettings();
}

void Player::togglePowerSaver()
{
    m_power_saver = !m_power_saver;
    applyFrameRate();
    applySpectrumFeed();
    applyAudioPowerSaver();
    refreshAlbumArt();
    saveSettings();
    showToast(m_power_saver ? "Power Saver: On" : "Power Saver: Off");
}

void Player::applySpectrumFeed()
{
    if (audio) {
        audio->setFFTEnabled(spectrumShown());
    }
}

void Player::applyAudioPowerSaver()
{
    if (audio) {
        audio->setPowerSaver(m_power_saver);
    }
}

void Player::noteInput()
{
    m_last_input_ms = SDL_GetTicks();
    if (m_frame_idle) {
        m_frame_idle = false;
        applyFrameRate();
        // Answer the input now, not at the end of an idle wait.
        synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
    }
}

void Player::updateFramePacing(bool animating, unsigned long pos_ms, unsigned long total_ms)
{
    const Uint32 now = SDL_GetTicks();
    const bool playing = state == PlayerState::Playing;
    // Where nothing need move, frames can be slow.
    const bool may_idle = m_power_saver || !playing || m_window_hidden;
    const bool active = animating
        || now - m_last_input_ms < kActiveAfterInputMs
        || ApplicationWidget::getInstance().hasToasts()
        || m_pause_fading
        || m_seek_direction != 0
        || m_is_dragging
        || SDL_GetMouseState(nullptr, nullptr) != 0
        || (playing && spectrumShown())
        || (playing && total_ms > 0 && pos_ms + kActiveBeforeEndMs >= total_ms);
    const bool idle = may_idle && !active;
    if (idle != m_frame_idle) {
        m_frame_idle = idle;
        applyFrameRate();
    }
}

void Player::cycleFFTMode()
{
    FFTMode next_mode;
    switch (fft->getFFTMode()) {
        case FFTMode::Original:  next_mode = FFTMode::Optimized; break;
        case FFTMode::Optimized: next_mode = FFTMode::NeomatIn;  break;
        case FFTMode::NeomatIn:  next_mode = FFTMode::NeomatOut; break;
        case FFTMode::NeomatOut: next_mode = FFTMode::Original;  break;
        default:                 next_mode = FFTMode::Original;  break; // Should not happen
    }
    setFFTMode(next_mode);
}

void Player::cycleLoopMode()
{
    LoopMode next_mode;
    switch (m_loop_mode) {
        case LoopMode::None: next_mode = LoopMode::All;  break;
        case LoopMode::All:  next_mode = LoopMode::One;  break;
        case LoopMode::One:  next_mode = LoopMode::None; break;
        default:             next_mode = LoopMode::None; break;
    }
    setLoopMode(next_mode);
}

void Player::toggleZoom()
{
    if (!screen) return;
    const int next = (screen->getLogicalScale() == 1) ? 2 : 1;
    screen->setLogicalScale(next);
    showToast(next == 1 ? "Scale: 1x" : "Scale: 2x (pixel-doubled)");
}

/**
 * @brief Handles key press events.
 * This function contains the main logic for all keyboard shortcuts.
 * @param keysym The SDL_keysym structure for the pressed key.
 * @return `true` if the event signals that the application should exit, `false` otherwise.
 */
bool Player::handleKeyPress(const SDL_keysym& keysym)
{
    // A window being moved from its control menu owns the keyboard: Escape
    // cancels the move (it must not reach the quit key), Enter settles it.
    if (WindowFrameWidget::routeMenuMoveKey(keysym)) {
        return false;
    }

    // An open context menu is modal for the keyboard, above everything.
    if (ContextMenuWidget::routeKey(keysym)) {
        m_swallow_text_input = true;
        return false;
    }

    // An open dropdown is modal for the keyboard: it must see keys before Tab
    // cycling and the focused-widget handlers, or a focused text box, list, or
    // button underneath it steals the menu's arrows, Enter, and Escape. That
    // is whichever bar has it open: the main one, the equalizer's, or the
    // Playlist Manager's.
    if (MenuBarWidget::routeKey(keysym)) {
        m_swallow_text_input = true;
        return false;
    }

    // Tab / Shift+Tab cycle keyboard focus through the active window's
    // controls (text inputs, lists, push buttons), Windows-style. Checked
    // before the focused-widget handlers so a text box can't swallow Tab.
    if (keysym.sym == SDLK_TAB) {
        if (focusNextWidget((keysym.mod & SDL_KMOD_SHIFT) != 0)) {
            return false;
        }
    }

    if (TextInputWidget::handleFocusedKeyPress(keysym)) {
        return false;
    }

    if (ComboBoxWidget::handleFocusedKeyPress(keysym)) {
        return false;
    }

    // A focused list view (click-to-focus, like the text inputs) claims Up/Down
    // for cursor movement, so they don't reach the global volume keys below,
    // and Enter to activate the cursor row.
    if (ListViewWidget::handleFocusedKeyPress(keysym)) {
        return false;
    }

    // A focused push button claims Enter (activate now) and Space (press;
    // activation on release, in handleKeyUp).
    if (ButtonWidget::handleFocusedKeyPress(keysym)) {
        return false;
    }
    // A focused checkbox claims Space (toggling on release, in handleKeyUp).
    if (CheckboxWidget::handleFocusedKeyPress(keysym)) {
        return false;
    }
    // A focused radio button claims Space (selecting on release) and the
    // arrow keys (moving the selection through its group).
    if (RadioButtonWidget::handleFocusedKeyPress(keysym)) {
        return false;
    }

    // Enter that no focused control claimed: the active window's default
    // button (the one wearing the bold border) fires.
    if ((keysym.sym == SDLK_RETURN || keysym.sym == SDLK_KP_ENTER) &&
        activateDefaultButton()) {
        return false;
    }

    // A mouse gesture in progress owns the interaction: an open menu consumes
    // every motion and the button release, so opening one mid-drag (e.g.
    // Alt+F while scrubbing the seek bar) starves the captured widget of its
    // release and wedges its drag state. Don't let keys OPEN a menu while a
    // capture is live (an already-open menu took its keys above).
    const bool menu_may_take_keys = Widget::getMouseCapturedWidget() == nullptr;

    // Alt+<letter> in the active window: its labels' mnemonics come before the
    // menus, as a Windows dialog's do.
    if ((keysym.mod & SDL_KMOD_ALT) && !(keysym.mod & SDL_KMOD_CTRL) &&
        menu_may_take_keys && focusMnemonicTarget(static_cast<int>(keysym.sym))) {
        return false;
    }

    // While the equalizer window is the ACTIVE window, offer keys to its menu
    // first so its Alt+<mnemonic> accelerators and open-menu navigation work.
    // The active-window gate matters: the EQ's "&Presets" mnemonic collides
    // with the main menu's "&Playback", and without it Alt+P always opened the
    // EQ dropdown — making the Playback menu unreachable by keyboard whenever
    // the equalizer existed anywhere on the desktop.
    if (menu_may_take_keys && m_eq_client && m_eq_window &&
        WindowFrameWidget::activeWindow() == m_eq_window &&
        m_eq_client->handleMenuKey(keysym)) {
        return false;
    }

    // Then the main menu bar, closed (an open one took its keys above): it
    // claims only Alt+<mnemonic>, to open a menu.
    if (menu_may_take_keys && m_menu_bar && m_menu_bar->handleKey(keysym)) {
        return false;
    }

    // An Alt chord nothing above claimed (a mistyped mnemonic, or one made
    // while a drag holds the mouse) ends here, as in Windows: the global
    // shortcuts below are bare keys, and Alt+Q must not quit nor Alt+N skip.
    if (keysym.mod & SDL_KMOD_ALT) {
        return false;
    }

    // Escape in the URL dialog cancels it, even with its text field unfocused,
    // instead of reaching the quit key below.
    if (keysym.sym == SDLK_ESCAPE && m_url_dialog &&
        WindowFrameWidget::activeWindow() == m_url_dialog) {
        closeUrlDialog();
        return false;
    }

    switch (keysym.sym) {
        case SDLK_ESCAPE: // NOLINT(bugprone-branch-clone)
        case SDLK_Q:
            return true; // Signal to exit

        case SDLK_N:
            nextTrack();
            break;

        case SDLK_P:
            // Shift+P opens the Playlist Manager test window; plain P is Previous
            // Track (P is already taken, so the window uses the shifted chord).
            if (keysym.mod & SDL_KMOD_SHIFT) {
                togglePlaylistManager();
            } else {
                prevTrack();
            }
            break;

        case SDLK_A:
            // Plain A toggles Album Art Mode. Shift+A, which opened the Album
            // Art window, is unbound while that window is hidden (see the
            // Playback menu).
            if (!(keysym.mod & SDL_KMOD_SHIFT)) {
                toggleAlbumArtMode();
            }
            break;

        case SDLK_S:
            if (PsyMP3::Core::shortcutHeld(keysym.mod)) { // Ctrl+S, ⌘S on macOS
                synthesizeUserEvent(DO_SAVE_PLAYLIST, nullptr, nullptr);
            } else {
                setShuffle(!getShuffle());
                showToast(getShuffle() ? "Shuffle: On" : "Shuffle: Off");
            }
            break;

#ifdef HAVE_FILEDIALOG
        case SDLK_O:
            if (PsyMP3::Core::shortcutHeld(keysym.mod)) { // Ctrl+O, ⌘O on macOS
                openTracksReplacingPlaylist();
            }
            break;

        case SDLK_I:
            queueTracksNext();
            break;

        case SDLK_L:
            openTemporaryTrackDialog();
            break;
#endif

        case SDLK_UP:
            volumeUp();
            break;

        case SDLK_DOWN:
            volumeDown();
            break;

        case SDLK_0: setIntensity(0); break;
        case SDLK_1: setIntensity(1); break;
        case SDLK_2: setIntensity(2); break;
        case SDLK_3: setIntensity(3); break;
        case SDLK_4: setIntensity(4); break;

        case SDLK_Z: setDelay(0.5f); break;
        case SDLK_X: setDelay(1.0f); break;
        case SDLK_C: setDelay(2.0f); break;

        case SDLK_LEFT:
            // Nothing to seek in a live stream: no scrub, no arrow.
            if (stream && stream->isLive()) {
                break;
            }
            // On the initial key press, capture the current position to seek from.
            if (m_seek_direction == 0 && stream) {
                m_seek_position_ms = stream->getPosition();
            }
            m_seek_direction = 1;
            if (!m_seek_left_indicator) {
                auto sfc = std::make_unique<Surface>(11, 7);
                sfc->line(0, 3, 10, 3, 255, 0, 0, 255); // shaft
                sfc->line(0, 3, 3, 0, 255, 0, 0, 255); // top arrowhead
                sfc->line(0, 3, 3, 6, 255, 0, 0, 255); // bottom arrowhead
                auto fading_widget = std::make_unique<FadingWidget>();
                m_seek_left_indicator = fading_widget.get();
                fading_widget->setSurface(std::move(sfc));
                fading_widget->setPos(Rect(380, 378, 11, 7));
                ApplicationWidget::getInstance().addWindow(std::move(fading_widget), ZOrder::UI);
            }
            m_seek_left_indicator->fadeIn();
            break;

        case SDLK_RIGHT:
            // Nothing to seek in a live stream: no scrub, no arrow.
            if (stream && stream->isLive()) {
                break;
            }
            // On the initial key press, capture the current position to seek from.
            if (m_seek_direction == 0 && stream) {
                m_seek_position_ms = stream->getPosition();
            }
            m_seek_direction = 2;
            if (!m_seek_right_indicator) {
                auto sfc = std::make_unique<Surface>(11, 7);
                sfc->line(0, 3, 10, 3, 0, 255, 0, 255); // shaft
                sfc->line(10, 3, 7, 0, 0, 255, 0, 255); // top arrowhead
                sfc->line(10, 3, 7, 6, 0, 255, 0, 255); // bottom arrowhead
                auto fading_widget = std::make_unique<FadingWidget>();
                m_seek_right_indicator = fading_widget.get();
                fading_widget->setSurface(std::move(sfc));
                fading_widget->setPos(Rect(628, 378, 11, 7));
                ApplicationWidget::getInstance().addWindow(std::move(fading_widget), ZOrder::UI);
            }
            m_seek_right_indicator->fadeIn();
            break;

        case SDLK_SPACE:
            playPause();
            break;

        case SDLK_R:
            this->seekTo(0);
            break;

        case SDLK_E:
            // Shift+E opens the Equalizer; plain E cycles the loop mode.
            if (keysym.mod & SDL_KMOD_SHIFT) {
                toggleEqualizerWindow();
            } else {
                cycleLoopMode();
            }
            break;

        case SDLK_F:
            cycleFFTMode();
            break;

        case SDLK_G:
            toggleZoom();
            break;

        case SDLK_Y:
            toggleShowLyrics();
            break;

        case SDLK_F1:
            showAboutWindow();
            break;

        case SDLK_F4:
            // Ctrl+F4 closes the active in-app window (Equalizer, Playlist
            // Manager, About, ...) via its on-close callback, exactly like the
            // titlebar close control — the classic MDI child-close chord.
            if (keysym.mod & SDL_KMOD_CTRL) {
                if (WindowFrameWidget* win = WindowFrameWidget::activeWindow()) {
                    win->requestClose();
                }
            }
            break;

#ifndef RELEASE_BUILD
        // H toggles test window H, the control demo (labels, a text field, a
        // checkbox, a button, a scrollbar). Development builds only: a release
        // build (configure --enable-release, the default for release
        // versions) leaves the key unbound.
        case SDLK_H:
            toggleTestWindowH();
            break;
#endif

        // The B and J keys (test window B, random windows) and M (mouse
        // handling mode; Shift+M, MPRIS error notifications) are deliberately
        // disabled: their handlers are intentionally omitted here. The
        // toggleTestWindowB/createRandomWindows/toggleMPRISErrorNotifications
        // methods are kept so they can be re-wired quickly if needed.

        default:
            // No action for other keys
            break;
    }

    return false; // Do not exit
}

/**
 * @brief Displays a short-lived "toast" notification on the screen.
 * Crossfades any existing toast into a newly created one.
 * @param message The text message to display.
 * @param duration_ms The duration in milliseconds for the toast to be visible.
 */
void Player::showToast(const std::string& message, Uint32 duration_ms)
{
    // Crossfade any existing toasts into the new one instead of snapping them
    // out immediately. The incoming toast uses its normal 350ms fade-in.
    ApplicationWidget::getInstance().removeAllToasts(ToastWidget::CROSSFADE_MS);
    
    // Convert to new ToastWidget system
    auto toast = std::make_unique<ToastWidget>(message, font.get(), static_cast<int>(duration_ms));
    
    // Position toast at center-bottom of screen
    Rect toast_pos = toast->getPos();
    toast_pos.x((640 - toast_pos.width()) / 2);  // Center horizontally
    toast_pos.y(354 - toast_pos.height() - 40);   // 40px above bottom of FFT area
    toast->setPos(toast_pos);
    
    // Add to the dedicated toast band so notifications stay above ordinary
    // windows without consuming the emergency/system overlay slot.
    ApplicationWidget::getInstance().addWindow(std::move(toast), ZOrder::TOAST);
}

/**
 * @brief Handles mouse button down events.
 * This is primarily used to detect when the user clicks on the progress bar to initiate a seek drag.
 * @param event The SDL_MouseButtonEvent structure.
 */
void Player::handleMouseButtonDown(const SDL_MouseButtonEvent& event)
{
    if (event.button == SDL_BUTTON_LEFT) {
        if (event.x >= 400 && event.x <= 620 &&
            event.y >= 374 && event.y <= 389) {
            // A live stream cannot be seeked: ignore the click.
            if (stream && !stream->isLive()) {
                m_is_dragging = true;
                // Don't seek here, just update the visual position and start the drag.
                int relative_x = event.x - 400;
                double progress_ratio = static_cast<double>(relative_x) / 220.0;
                m_drag_position_ms = static_cast<unsigned long>(stream->getLength() * progress_ratio);
                synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
                m_drag_start_x = event.x;
                m_drag_start_time = SDL_GetTicks();
            }
        }
    }
}

/**
 * @brief Handles mouse motion events.
 * If a drag-seek is in progress, this updates the visual position of the progress bar.
 * @param event The SDL_MouseMotionEvent structure.
 */
void Player::handleMouseMotion(const SDL_MouseMotionEvent& event)
{
    if (m_is_dragging && stream && stream->getLength() > 0 &&
        event.x >= 400 && event.x <= 620 &&
        event.y >= 370 && event.y <= 385) {
        int relative_x = event.x - 400; // 0 to 220
        double progress_ratio = static_cast<double>(relative_x) / 220.0;
        m_drag_position_ms = static_cast<unsigned long>(stream->getLength() * progress_ratio);
        synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr); // Update display during drag
    }
}

/**
 * @brief Handles mouse button up events.
 * If a drag-seek was in progress, this finalizes the seek by sending the actual seek command.
 * @param event The SDL_MouseButtonEvent structure.
 */
void Player::handleMouseButtonUp(const SDL_MouseButtonEvent& event)
{
    if (event.button == SDL_BUTTON_LEFT && m_is_dragging) {
        // The actual seek happens here, on mouse release.
        if (stream) {
            seekTo(m_drag_position_ms);
        }
        m_is_dragging = false;
    }
}

/**
 * @brief Handles key release events.
 * This is used to stop continuous actions, such as keyboard seeking.
 * @param keysym The SDL_keysym structure for the released key.
 */
void Player::handleKeyUp(const SDL_keysym& keysym)
{
    // A focused button pressed with Space commits its activation on release.
    if (ButtonWidget::handleFocusedKeyUp(keysym)) {
        return;
    }
    // Likewise a focused checkbox toggles, and a radio button selects, on
    // Space's release.
    if (CheckboxWidget::handleFocusedKeyUp(keysym)) {
        return;
    }
    if (RadioButtonWidget::handleFocusedKeyUp(keysym)) {
        return;
    }

    switch (keysym.sym) {
        case SDLK_LEFT:
        case SDLK_RIGHT:
            if (keysym.sym == SDLK_LEFT && m_seek_left_indicator) {
                m_seek_left_indicator->fadeOut();
            }
            if (keysym.sym == SDLK_RIGHT && m_seek_right_indicator) {
                m_seek_right_indicator->fadeOut();
            }
            // Commit a final seek to the exact scrub target — the render-loop
            // throttle may have skipped the last accumulated position — then
            // reset the throttle timers so the next hold starts fresh.
            if (m_seek_direction != 0) {
                m_seek_direction = 0;
                seekTo(m_seek_position_ms);
            }
            m_seek_last_tick_ms = 0;
            m_seek_last_exec_ms = 0;
            break;
        default:
            break;
    }
}

/**
 * @brief Handles custom SDL user events.
 * This is the main entry point for processing events sent from background threads,
 * such as track loading results, or from the GUI timer.
 * @param event The SDL_UserEvent structure.
 * @return `true` if the event signals that the application should exit, `false` otherwise.
 */
bool Player::handleUserEvent(const SDL_UserEvent& event)
{
    switch(event.code) {
        case START_FIRST_TRACK: 
            handleStartFirstTrackEvent();
            break;
        case DO_NEXT_TRACK: 
            handleDoNextTrackEvent();
            break;
        case DO_PREV_TRACK:
            handleDoPrevTrackEvent();
            break;
        case TRACK_LOAD_SUCCESS: 
            handleTrackLoadSuccessEvent(static_cast<TrackLoadResult*>(event.data1));
            break;
        case TRACK_LOAD_FAILURE:
            handleTrackLoadFailureEvent(static_cast<TrackLoadResult*>(event.data1));
            break;
        case TRACK_PRELOAD_SUCCESS:
            handleTrackPreloadSuccessEvent(static_cast<TrackLoadResult*>(event.data1));
            break;
        case TRACK_PRELOAD_FAILURE:
            handleTrackPreloadFailureEvent(static_cast<TrackLoadResult*>(event.data1));
            break;
        case RUN_GUI_ITERATION:
            handleRunGuiIterationEvent();
            break;
        case TRACK_SEAMLESS_SWAP:
            handleTrackSeamlessSwapEvent();
            break;
        case DO_SAVE_PLAYLIST:
            handleDoSavePlaylistEvent();
            break;
        case SHOW_NOTIFICATION:
            handleShowNotificationEvent(static_cast<std::pair<std::string, NotificationType>*>(event.data1));
            break;
        case DO_SET_LOOP_MODE:
            handleDoSetLoopModeEvent(static_cast<LoopMode>(reinterpret_cast<intptr_t>(event.data1)));
            break;
#ifdef PSYMP3_MAC_NOWPLAYING
        case MEDIA_COMMAND:
            handleMediaCommandEvent(reinterpret_cast<intptr_t>(event.data1),
                                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(event.data2)));
            break;
#endif
#ifdef PSYMP3_MAC_MENUBAR
        case MENU_COMMAND:
            runMacMenuItem(static_cast<int>(reinterpret_cast<intptr_t>(event.data1)));
            break;
#endif
    }
    return false; // Do not exit
}

#ifdef PSYMP3_MAC_MENUBAR
namespace {

/** @brief The leaves of the menus in the macOS menu bar, by their id there. */
std::vector<PsyMP3::Widget::UI::MenuItem> g_mac_menu_leaves;

/**
 * @brief One of PsyMP3's menu items as the macOS menu bar takes it; each
 *        leaf is kept in g_mac_menu_leaves and numbered by its place there.
 * @param item The item.
 * @return Its shape, with ids for its leaves.
 */
PsyMP3::Core::MacMenuBar::Item toMacMenuItem(const PsyMP3::Widget::UI::MenuItem& item)
{
    PsyMP3::Core::MacMenuBar::Item out;
    out.label = item.label;
    out.separator = item.separator;
    if (!item.submenu.empty()) {
        for (const auto& child : item.submenu) out.children.push_back(toMacMenuItem(child));
    } else if (!item.separator) {
        out.id = static_cast<int>(g_mac_menu_leaves.size());
        g_mac_menu_leaves.push_back(item);
        // Its own macOS equivalent, or its hint when that is already a ⌘ one ("⌘O").
        static const std::string kCommand = "⌘";
        out.key_equivalent = !item.mac_shortcut.empty() ? item.mac_shortcut
                           : item.shortcut.compare(0, kCommand.size(), kCommand) == 0 ? item.shortcut
                           : std::string();
    }
    return out;
}

/**
 * @brief The leaf with @p id, if there is one.
 * @param id Its id.
 * @return It, or null.
 */
const PsyMP3::Widget::UI::MenuItem* macMenuLeaf(int id)
{
    return id >= 0 && static_cast<size_t>(id) < g_mac_menu_leaves.size() ? &g_mac_menu_leaves[id] : nullptr;
}

} // namespace

/**
 * @brief Mirror @p menus in the macOS menu bar. A picked item becomes a
 *        MENU_COMMAND, run from the event loop; whether it is enabled or
 *        checked the bar asks its own predicates, each time a menu opens.
 * @param menus The main menu bar's menus, name and items.
 */
void Player::installMacMenuBar(const std::vector<std::pair<std::string, std::vector<PsyMP3::Widget::UI::MenuItem>>>& menus)
{
    using PsyMP3::Core::MacMenuBar;
    g_mac_menu_leaves.clear();
    std::vector<MacMenuBar::Menu> mac_menus;
    for (const auto& menu : menus) {
        MacMenuBar::Menu m;
        m.title = menu.first;
        for (const auto& item : menu.second) m.items.push_back(toMacMenuItem(item));
        mac_menus.push_back(std::move(m));
    }
    MacMenuBar::Callbacks callbacks;
    callbacks.activate = [](int id) {
        Player::synthesizeUserEvent(MENU_COMMAND, reinterpret_cast<void*>(static_cast<intptr_t>(id)), nullptr);
    };
    callbacks.enabled = [](int id) {
        const auto* leaf = macMenuLeaf(id);
        return leaf && leaf->isEnabled();
    };
    callbacks.checked = [](int id) {
        const auto* leaf = macMenuLeaf(id);
        return leaf && leaf->checked && leaf->checked();
    };
    MacMenuBar::install(mac_menus, callbacks);
}

/**
 * @brief Run the menu bar item with @p id, as the in-window menu would.
 * @param id Its id.
 */
void Player::runMacMenuItem(int id)
{
    const auto* leaf = macMenuLeaf(id);
    if (leaf && leaf->action && leaf->isEnabled()) leaf->action();
}
#endif // PSYMP3_MAC_MENUBAR

#ifdef PSYMP3_MAC_NOWPLAYING
/**
 * @brief Carry out a system media command, as MPRIS's own methods do.
 * @param command     The MacNowPlaying::Command.
 * @param position_ms Where a seek goes.
 */
void Player::handleMediaCommandEvent(intptr_t command, uint64_t position_ms)
{
    using Command = PsyMP3::Core::MacNowPlaying::Command;
    switch (static_cast<Command>(command)) {
        case Command::Play: play(); break;
        case Command::Pause: pause(); break;
        case Command::TogglePlayPause: playPause(); break;
        case Command::Stop: stop(); break;
        case Command::Next: nextTrack(); break;
        case Command::Previous: prevTrack(); break;
        case Command::SeekTo:
            // seekTo() refuses a live stream itself.
            seekTo(static_cast<unsigned long>(position_ms));
            break;
    }
    publishMacNowPlaying();
}

/**
 * @brief Send macOS's Now Playing the track, position, state and cover.
 */
void Player::publishMacNowPlaying()
{
    using PsyMP3::Core::MacNowPlaying;
    if (!stream || state == PlayerState::Stopped) {
        MacNowPlaying::update({}, {}, {}, 0, 0, MacNowPlaying::State::Stopped, {});
        return;
    }
    uint64_t position_ms = 0;
    if (audio && audio->getRate() > 0) {
        position_ms = audio->getSamplesPlayed() * 1000 / static_cast<uint64_t>(audio->getRate());
    }
    const std::optional<PsyMP3::Tag::Picture> cover = stream->getCoverArt();
    static const std::vector<uint8_t> kNoArtwork;
    MacNowPlaying::update(stream->getArtist().to8Bit(true), stream->getTitle().to8Bit(true),
                          stream->getAlbum().to8Bit(true),
                          stream->isLive() ? 0 : static_cast<uint64_t>(stream->getLength()), position_ms,
                          state == PlayerState::Playing ? MacNowPlaying::State::Playing : MacNowPlaying::State::Paused,
                          cover ? cover->data : kNoArtwork);
}
#endif // PSYMP3_MAC_NOWPLAYING

/**
 * @brief Initialises SDL and all subsystems, builds the UI widget tree, and starts background threads.
 *
 * Must be called once before `EventLoop()`. Returns `false` and logs an error
 * if SDL initialisation fails. On success, the main window is visible and the
 * playlist populator thread is running.
 *
 * @param options Parsed command-line / configuration options.
 * @return `true` on success, `false` if any critical initialisation step failed.
 */
bool Player::Initialize(const PlayerOptions& options) {
    // Apply settings from the parsed options.
    scalefactor = options.scalefactor;
    decayfactor = options.decayfactor;
    m_automated_test_mode = options.automated_test_mode;
    m_unattended_quit = options.unattended_quit;
    m_show_mpris_errors = options.show_mpris_errors;

    // Initialize only the SDL subsystems needed to bring up the UI promptly.
    // Audio is initialized on demand in Audio::setup() so a stuck backend
    // (for example PipeWire) cannot hang the entire application at startup.
    // SDL3: SDL_Init returns bool (true on success); the timer subsystem no
    // longer exists as a separate flag (timers are always available).
    if ( !SDL_Init( SDL_INIT_VIDEO ) )
    {
        Debug::log("system", "Unable to init SDL: ", SDL_GetError());
        return false;
    }



    Debug::log("system", "System::getStoragePath: ", System::getStoragePath().to8Bit(true));
    Debug::log("system", "System::getUser: ", System::getUser().to8Bit(true));
    Debug::log("system", "System::getHome: ", System::getHome().to8Bit(true));

    // Initialize UI and essential components first to show the window quickly.
    screen = std::make_unique<Display>();
    // Apply the persisted zoom level (loadSettings ran before the Display existed).
    if (screen && m_pending_scale != 1) {
        screen->setLogicalScale(m_pending_scale);
    }
#ifndef _WIN32
    // Set the SDL window/taskbar icon from the raw RGBA blob shipped in the data
    // dir (best-effort; a missing icon is non-fatal). Windows uses the icon
    // compiled into the exe via res/psymp3.rc, so this is Unix-only.
    {
        constexpr int icon_w = 128, icon_h = 128;
        constexpr size_t icon_bytes = static_cast<size_t>(icon_w) * icon_h * 4;
        for (const std::string& path : { dataDir() + "/psymp3.rgba", std::string("./res/psymp3.rgba") }) {
            std::ifstream f(path, std::ios::binary);
            if (!f) continue;
            std::vector<uint8_t> rgba(icon_bytes);
            if (f.read(reinterpret_cast<char*>(rgba.data()), icon_bytes) &&
                static_cast<size_t>(f.gcount()) == icon_bytes) {
                screen->setWindowIcon(rgba.data(), icon_w, icon_h);
                break;
            }
        }
    }
#endif
    // SDL3: text input is per-window and must be started explicitly on the
    // window once it exists (SDL2 enabled it globally at init time).
    if (screen && screen->getWindowHandle()) {
        SDL_StartTextInput(screen->getWindowHandle());
    }
    system = std::make_unique<System>();
#ifdef _WIN32
    System::setMainWindow(screen->getWindowHandle());
    Debug::log("system", "System::getHwnd: ", std::hex, System::getHwnd());
    system->InitializeIPC(this);
    // SDL3: route native window messages (WM_COMMAND from the taskbar thumb
    // buttons, and the shell's TaskbarButtonCreated) to us through a Windows
    // message hook (SDL_SYSWMEVENT no longer exists).
    SDL_SetWindowsMessageHook(win32MessageHook, this);
    // Try once now; if the taskbar button doesn't exist yet the shell will send
    // TaskbarButtonCreated later and the SYSWMEVENT handler retries.
    system->setupThumbBar();
#endif
#if defined(_WIN32)
    // Font is embedded in the exe (see loadUiFont); no external vera.ttf needed.
    font = loadUiFont(12);
    // Create a larger font for status indicators like the pause message.
    m_large_font = loadUiFont(36);
#else
    const std::string data_dir = dataDir();
    font = std::make_unique<Font>(TagLib::String(data_dir + "/vera.ttf", TagLib::String::UTF8), 12);
    // Create a larger font for status indicators like the pause message.
    m_large_font = std::make_unique<Font>(TagLib::String(data_dir + "/vera.ttf", TagLib::String::UTF8), 36);
    // Fallback faces for the scripts DejaVu lacks, which would otherwise draw
    // as rows of .notdef boxes. The user's own fonts -- extra.ttf, then their
    // fonts folder -- come first so they win for whatever they cover; the
    // bundled notocjk.ttf always follows with CJK, Kana and Hangul. The
    // source-tree paths keep both files working when running uninstalled.
    const auto addDataFont = [&data_dir](Font* f, const std::string& name) {
        if (!f->addFallback(TagLib::String(data_dir + "/" + name, TagLib::String::UTF8))) {
            f->addFallback(TagLib::String("res/" + name, TagLib::String::UTF8));
        }
    };
    for (Font* f : {font.get(), m_large_font.get()}) {
        addDataFont(f, "extra.ttf");
        addUserFonts(*f);
        addDataFont(f, "notocjk.ttf");
    }
#endif // _WIN32
    Debug::log("font", "font->isValid(): ", font->isValid());

    // Create an empty playlist. It will be populated in the background.
    playlist = std::make_unique<Playlist>();
    // Apply the persisted shuffle state (no toast/MPRIS churn at startup).
    playlist->setShuffle(m_pending_shuffle);
    playlist->setAvoidDupes(m_pending_avoid_dupes);

    fft = std::make_unique<FastFourier>();
    mutex = std::make_unique<std::mutex>();

    // Set FFT mode after FFT object is created
    fft->setFFTMode(options.fft_mode);

    // NOTE (branch inapp-menu): the native Win32 menu (installWin32Menu) is
    // intentionally NOT used here; this branch uses the cross-platform in-app
    // MenuBarWidget built below, after the widget tree exists.

    // Initialize the ApplicationWidget as the root of the widget tree
    ApplicationWidget& app_widget = ApplicationWidget::getInstance(*screen);
    m_ui_root = &app_widget; // Reference to singleton - not owned
    
    // Add UI elements directly to ApplicationWidget (acts as the desktop/background)
    
    // Create a spectrum analyzer widget and add it to ApplicationWidget
    auto spectrum_widget = std::make_unique<SpectrumAnalyzerWidget>(640, 354);
    spectrum_widget->setPos(Rect(0, 0, 640, 354));
    // With a renderer, the spectrum is drawn on the GPU beneath the frame.
    if (screen->hasUnderlay()) {
        spectrum_widget->useUnderlay(screen.get());
    }
    m_spectrum_widget = spectrum_widget.get(); // Keep raw pointer for updates
    app_widget.addChild(std::move(spectrum_widget)); // ApplicationWidget takes ownership

    // Album Art Mode's canvas, over the part of the same area that the menu
    // bar leaves showing: the cover at the full height of that (or the full
    // width, for a wide one) on a blurred copy of itself. The spectrum runs
    // under the bar; a cover would only lose its top edge there. Hidden until
    // the mode is on; refreshAlbumArt() swaps it with the spectrum.
    constexpr int kArtTop = MenuBarWidget::BAR_H;
    constexpr int kArtHeight = 354 - kArtTop;
    auto visualizer_art = std::make_unique<AlbumArtWidget>(640, kArtHeight, font.get());
    visualizer_art->setPos(Rect(0, kArtTop, 640, kArtHeight));
    visualizer_art->setBackgroundColor(0, 0, 0);
    visualizer_art->setBackdrop(true);
    visualizer_art->setVisible(false);
    m_visualizer_art = visualizer_art.get();
    app_widget.addChild(std::move(visualizer_art));

    // Group the lower HUD under a solid black panel so the entire strip is
    // cleared together before any labels or progress elements repaint.
    auto hud_panel = std::make_unique<LayoutWidget>(640, 50, false);
    hud_panel->setPos(Rect(0, 354, 640, 50));
    hud_panel->setBackgroundColor(0, 0, 0);
    auto* hud_panel_ptr = hud_panel.get();
    
    // Create progress bar frame widget with hierarchical structure inside the HUD panel
    auto progress_frame_widget = std::make_unique<ProgressBarFrameWidget>();
    progress_frame_widget->setPos(Rect(399, 20, 222, 16));
    m_progress_widget = progress_frame_widget->getProgressBar(); // Get nested progress bar
    hud_panel_ptr->addChild(std::move(progress_frame_widget));
    
    // Set up progress bar callbacks for seeking
    m_progress_widget->setOnSeekStart([this](double progress) {
        m_is_dragging = true;
        if (stream) {
            m_drag_position_ms = static_cast<unsigned long>(stream->getLength() * progress);
        }
    });
    
    m_progress_widget->setOnSeekUpdate([this](double progress) {
        if (stream && m_is_dragging) {
            m_drag_position_ms = static_cast<unsigned long>(stream->getLength() * progress);
        }
    });
    
    m_progress_widget->setOnSeekEnd([this](double progress) {
        if (stream && m_is_dragging) {
            m_drag_position_ms = static_cast<unsigned long>(stream->getLength() * progress);
            seekTo(m_drag_position_ms);
        }
        m_is_dragging = false;
    });
    
    auto add_label = [&](Widget& parent, const std::string& key, const Rect& pos, bool marquee = false) {
        auto label = std::make_unique<Label>(font.get(), pos);
        label->setMarqueeEnabled(marquee);
        m_labels[key] = label.get(); // Store non-owning pointer in map
        parent.addChild(std::move(label));
    };

    add_label(*hud_panel_ptr, "artist",   Rect(1, 4, 240, 16), true);
    add_label(*hud_panel_ptr, "title",    Rect(1, 19, 350, 16), true);
    add_label(*hud_panel_ptr, "album",    Rect(1, 34, 350, 16), true);
    add_label(*hud_panel_ptr, "playlist", Rect(270, 4, 120, 16));
    // 165 wide, not 150: the full "Position: M:SS.hh / M:SS.hh" text clipped
    // its last digit at the old width.
    add_label(*hud_panel_ptr, "position", Rect(400, 3, 165, 16));

    // Repeat/Shuffle/Power Saver indicators: in the row above the progress
    // bar, right of the position text, 2 pixels in from the window's right
    // edge, so the position text keeps its room.
    {
        constexpr int w = PlaybackIndicatorsWidget::kWidth;
        auto indicators = std::make_unique<PlaybackIndicatorsWidget>(w, 16);
        indicators->setPos(Rect(640 - 2 - w, 1, w, 16));
        indicators->setCallbacks(
            [this]{ cycleLoopMode(); },
            [this]{ setShuffle(!getShuffle()); },
            [this]{ togglePowerSaver(); });
        m_playback_indicators = indicators.get();
        hud_panel_ptr->addChild(std::move(indicators));
    }
    // Shifted down by the menu-bar height so the in-app menu bar doesn't cover them.
    add_label(app_widget,     "scale",    Rect(525, MenuBarWidget::BAR_H + 0, 115, 16));
    add_label(app_widget,     "decay",    Rect(525, MenuBarWidget::BAR_H + 15, 115, 16));
    add_label(app_widget,     "fft_mode", Rect(525, MenuBarWidget::BAR_H + 30, 115, 16));
    add_label(app_widget,     "fps",      Rect(525, MenuBarWidget::BAR_H + 45, 115, 16));

    app_widget.addChild(std::move(hud_panel));

    // In-app menu bar (cross-platform, top-most overlay). Mirrors the I, L, F,
    // Z/X/C and 1-4 keys; items call the same actions the keys do.
    {
        using MI = MenuBarWidget::Item;
        auto menu_bar = std::make_unique<MenuBarWidget>(640, 400, font.get());
        m_menu_bar = menu_bar.get();

        // Maximized windows fill the canvas below the menu bar (so the bar stays
        // reachable) down to the bottom of the base 640x404 surface.
        WindowFrameWidget::setMaximizeArea(Rect(0, MenuBarWidget::BAR_H, 640, 404 - MenuBarWidget::BAR_H));

        // The file-chooser actions (and Clear Playlist) are shown in every build
        // but greyed out when there is no native file-dialog toolkit. The action
        // bodies are compiled out in that case; the disabled state keeps them from
        // firing anyway.
        std::vector<MI> file_items;
        auto fd_enabled = [this]{ return hasFileDialog(); };
        file_items.push_back(MI::leaf("&Open Tracks...", [this]{
#ifdef HAVE_FILEDIALOG
            openTracksReplacingPlaylist();
#endif
        }, nullptr, PsyMP3::Core::shortcutHint("O"), fd_enabled));
        file_items.push_back(MI::leaf("Open &URL...", [this]{ openUrl(); }));
#ifdef PSYMP3_MAC_MENUBAR
        file_items.back().mac_shortcut = "⌘U"; // Apple Music's Open Stream URL
#endif
        file_items.push_back(MI::leaf("&Clear Playlist", [this]{ clearPlaylist(); }, nullptr, "", fd_enabled));
        file_items.push_back(MI::sep());
        file_items.push_back(MI::leaf("Queue Track &Next...", [this]{
#ifdef HAVE_FILEDIALOG
            queueTracksNext();
#endif
        }, nullptr, "I", fd_enabled));
        file_items.push_back(MI::leaf("&Queue Track...", [this]{
#ifdef HAVE_FILEDIALOG
            queueTracksEnd();
#endif
        }, nullptr, "", fd_enabled));
        file_items.push_back(MI::leaf("&Play Now...", [this]{
#ifdef HAVE_FILEDIALOG
            openTemporaryTrackDialog();
#endif
        }, nullptr, "L", fd_enabled));
        file_items.push_back(MI::sep());
        file_items.push_back(MI::leaf("Media &Information...", [this]{ toggleMediaInfoWindow(); }));
#ifdef PSYMP3_MAC_MENUBAR
        file_items.back().mac_shortcut = "⌘I"; // Get Info
#endif
        file_items.push_back(MI::sep());
        file_items.push_back(MI::leaf("E&xit", []{ Player::synthesizeUserEvent(QUIT_APPLICATION, nullptr, nullptr); }));
        menu_bar->addMenu("&File", std::move(file_items));

        // Playback: mirrors Space (pause), P/N (prev/next), Up/Down (volume).
        std::vector<MI> playback_items;
        playback_items.push_back(MI::leaf("&Pause", [this]{ playPause(); },
            [this]{ return state == PlayerState::Paused; }, "Space"));
        playback_items.push_back(MI::sep());
        playback_items.push_back(MI::leaf("Pre&vious Track", [this]{ prevTrack(); }, nullptr, "P"));
#ifdef PSYMP3_MAC_MENUBAR
        playback_items.back().mac_shortcut = "⌘←"; // as in Apple Music
#endif
        playback_items.push_back(MI::leaf("&Restart Track", [this]{ seekTo(0); }, nullptr, "R"));
        playback_items.push_back(MI::leaf("&Next Track", [this]{ nextTrack(); }, nullptr, "N"));
#ifdef PSYMP3_MAC_MENUBAR
        playback_items.back().mac_shortcut = "⌘→";
#endif
        playback_items.push_back(MI::sep());
        // Repeat submenu (radio) over the same loop-mode state the E key cycles.
        auto repeat_item = [this](const char* label, LoopMode mode) {
            return MI::leaf(label,
                [this, mode]{ setLoopMode(mode); },
                [this, mode]{ return getLoopMode() == mode; });
        };
        playback_items.push_back(MI::sub("&Repeat", {
            repeat_item("&None", LoopMode::None),
            repeat_item("Repeat &One", LoopMode::One),
            repeat_item("Repeat &All", LoopMode::All),
        }));
        // Shuffle toggle (checkmark shows when on), in the same section as Repeat.
        playback_items.push_back(MI::leaf("&Shuffle",
            [this]{ setShuffle(!getShuffle()); },
            [this]{ return getShuffle(); }, "S"));
        // Only shuffle can put a copy of the current track next.
        playback_items.push_back(MI::leaf("&Avoid Dupes",
            [this]{ setAvoidDupes(!getAvoidDupes()); },
            [this]{ return getAvoidDupes(); }, "",
            [this]{ return getShuffle(); }));
        playback_items.push_back(MI::sep());
        playback_items.push_back(MI::leaf("Volume &Up", [this]{ volumeUp(); }, nullptr, "Up"));
#ifdef PSYMP3_MAC_MENUBAR
        playback_items.back().mac_shortcut = "⌘↑"; // as in Apple Music
#endif
        playback_items.push_back(MI::leaf("Volume &Down", [this]{ volumeDown(); }, nullptr, "Dn"));
#ifdef PSYMP3_MAC_MENUBAR
        playback_items.back().mac_shortcut = "⌘↓";
#endif
        playback_items.push_back(MI::sep());
        playback_items.push_back(MI::leaf("&Equalizer...", [this]{ toggleEqualizerWindow(); }, nullptr, "Shift+E"));
#ifdef PSYMP3_MAC_MENUBAR
        playback_items.back().mac_shortcut = "⌥⌘E"; // as in Apple Music
#endif
        playback_items.push_back(MI::leaf("Playlist &Manager...", [this]{ togglePlaylistManager(); }, nullptr, "Shift+P"));
        // The Album Art window (toggleAlbumArtWindow) is hidden: it has no
        // menu item and no key, and Album Art Mode is the way to see a cover.
        // The window's code is kept so that it can be offered again.
        // Power Saver holds Album Art Mode on, ticked and greyed out.
        playback_items.push_back(MI::leaf("Album Art M&ode", [this]{ toggleAlbumArtMode(); },
            [this]{ return albumArtModeShown(); }, "A",
            [this]{ return !m_power_saver; }));
        menu_bar->addMenu("&Playback", std::move(playback_items));

        /*
         * The spectrum's settings and Target FPS are greyed out under Power
         * Saver, which draws no spectrum and sets its own frame rate; they
         * still tick the user's choices.
         */
        auto fft_mode_item = [this](const char* label, FFTMode mode) {
            return MI::leaf(label,
                [this, mode]{ setFFTMode(mode); },
                [this, mode]{ return fft->getFFTMode() == mode; }, "",
                [this]{ return !m_power_saver; });
        };
        auto delay_item = [this](const char* label, float value, const char* sc = "") {
            return MI::leaf(label,
                [this, value]{ setDelay(value); },
                [this, value]{ return decayfactor == value; }, sc,
                [this]{ return !m_power_saver; });
        };
        auto intensity_item = [this](const char* label, int value) {
            return MI::leaf(label,
                [this, value]{ setIntensity(value); },
                [this, value]{ return scalefactor == value; }, "",
                [this]{ return !m_power_saver; });
        };
        auto fps_item = [this](const char* label, int fps) {
            return MI::leaf(label,
                [this, fps]{ setTargetFps(fps); },
                [this, fps]{ return m_target_fps == fps; }, "",
                [this]{ return !m_power_saver; });
        };

        std::vector<MI> settings_items;
        settings_items.push_back(MI::sub("FFT Mode", {
            fft_mode_item("mat-og", FFTMode::Original),
            fft_mode_item("vibe-1", FFTMode::Optimized),
            fft_mode_item("neomat-in", FFTMode::NeomatIn),
            fft_mode_item("neomat-out", FFTMode::NeomatOut),
        }));
        settings_items.push_back(MI::sub("Delay", {
            delay_item("&Long", 0.5f, "Z"),
            delay_item("&Normal", 1.0f, "X"),
            delay_item("&Short", 2.0f, "C"),
        }));
        settings_items.push_back(MI::sub("Intensity", {
            intensity_item("1", 1), intensity_item("2", 2),
            intensity_item("3", 3), intensity_item("4", 4),
        }));
        settings_items.push_back(MI::sub("Target FPS", {
            fps_item("30", 30),
            fps_item("60", 60),
            fps_item("120", 120),
            MI::sep(),
            fps_item("Unlimited", 0),
        }));
        settings_items.push_back(MI::sep());
        settings_items.push_back(MI::leaf("2x &Zoom", [this]{ toggleZoom(); },
            [this]{ return screen && screen->getLogicalScale() == 2; }, "G"));
        settings_items.push_back(MI::leaf("&Power Saver", [this]{ togglePowerSaver(); },
            [this]{ return m_power_saver; }));
        settings_items.push_back(MI::leaf("Show L&yrics", [this]{ toggleShowLyrics(); },
            [this]{ return m_show_lyrics; }, "Y"));
        settings_items.push_back(MI::leaf("Show &Debug", [this]{ toggleShowDebug(); },
            [this]{ return m_show_debug; }));
        settings_items.push_back(MI::sep());
        settings_items.push_back(MI::leaf("&Last.fm Credentials...",
            [this]{ toggleLastFmCredentialsWindow(); }));
        settings_items.push_back(MI::leaf("&Discord Presence", [this]{ toggleDiscordPresence(); },
            [this]{ return m_discord_presence; }));
        menu_bar->addMenu("&Settings", std::move(settings_items));

        // Help: the About dialog (also on F1).
        std::vector<MI> help_items;
        help_items.push_back(MI::leaf("&About", [this]{ showAboutWindow(); }, nullptr, "F1"));
        menu_bar->addMenu("&Help", std::move(help_items));

        menu_bar->setZOrder(ZOrder::MAX); // sort above toasts
#ifdef PSYMP3_MAC_MENUBAR
        // The same menus in the macOS menu bar, doing the same things.
        installMacMenuBar(menu_bar->menus());
#endif
        app_widget.addWindow(std::move(menu_bar), ZOrder::MAX);
    }
    // Default loop mode on start is None (non-persistence path); a persisted
    // loop_mode= from settings overrides it (m_pending_loop_mode stays None when
    // there was nothing to load).
    m_loop_mode = m_pending_loop_mode;

    // Initialize lyrics widget and add to application window system
    auto lyrics_widget = std::make_unique<LyricsWidget>(font.get(), 640);
    m_lyrics_widget = lyrics_widget.get();
    m_lyrics_widget->setVisible(m_show_lyrics); // persisted Settings -> Show Lyrics
    app_widget.addWindow(std::move(lyrics_widget), ZOrder::UI);

    // A persisted Album Art Mode takes the spectrum's place from the start.
    refreshAlbumArt();

    // Set up the shared data struct for the audio thread.
    // The stream pointer will be null initially.
    

    // If command line arguments are provided, start populating the playlist
    // and load the first track in a background thread. Otherwise, when "Persist
    // Playlist" is on, reload the saved session playlist instead.
    std::vector<std::string> startup_files = options.files;
    if (startup_files.empty() && m_persist_playlist) {
        std::ifstream session(System::pathFromUtf8(sessionPlaylistPath()));
        if (session.good()) {
            startup_files.push_back(sessionPlaylistPath());
            // Resume where the previous session left off (session_track in
            // psymp3.conf). Armed before the populator thread starts, so the
            // thread-creation ordering makes it safely visible there.
            m_restore_session_track = m_session_track;
            Debug::log("player", "Persist Playlist: reloading session playlist, resuming at track ",
                       m_session_track);
        }
    }
    if (!startup_files.empty()) {
        m_playlist_populator_thread = std::thread(&Player::playlistPopulatorLoop, this, startup_files);
        state = PlayerState::Stopped; // Will transition to playing when track loads
    } else {
        // No files, start with stopped state and an empty screen.
        state = PlayerState::Stopped;
        updateInfo();
        // Force one GUI update to show the initial empty state
        synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
    }

    if (m_automated_test_mode) {
        Debug::log("test", "Automated test mode enabled.");
    }
    m_app_loop_timer_id = SDL_AddTimer(s_app_loop_interval_ms.load(), Player::AppLoopTimer, nullptr);
    if (s_unlimited_fps.load(std::memory_order_relaxed)) {
        // Persisted Unlimited FPS: start the self-driving iteration chain now
        // rather than waiting up to kUnlimitedWatchdogMs for the watchdog.
        synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
    }
    if (m_automated_test_mode) {
        m_automated_test_timer_id = SDL_AddTimer(1000, Player::AutomatedTestTimer, this);
    }

    return true;
}

/**
 * @brief Runs the SDL main event loop until the application is requested to quit.
 *
 * Processes `SDL_EVENT_KEY_DOWN`, `SDL_EVENT_KEY_UP`, `SDL_MOUSEBUTTON*`, `SDL_EVENT_MOUSE_MOTION`,
 * `SDL_EVENT_USER`, and `SDL_EVENT_QUIT` events, dispatching them to the appropriate
 * handlers. Calls `processDeferredDeletions()` after each event.
 */
void Player::EventLoop() {
    // Keep the GUI thread (FFT + rendering) on its own core so the decoder and
    // playback threads, pinned to other cores, don't fight it for CPU. No-op
    // below 3 cores or off Windows/Linux.
    System::pinThreadToRole(System::CpuRole::Gui);

    bool done = false;
    while (!done) {
        // message processing loop
        SDL_Event event;
        while (SDL_WaitEvent(&event)) {
            // Map mouse positions from window coords into logical coords so
            // hit-testing matches the unscaled widget tree. Relative deltas
            // (xrel/yrel) are left in window units to avoid truncating
            // 1-pixel motions to zero.
            if (screen) {
                const int s = screen->getLogicalScale();
                if (s > 1) {
                    switch (event.type) {
                        case SDL_EVENT_MOUSE_BUTTON_DOWN:
                        case SDL_EVENT_MOUSE_BUTTON_UP:
                            event.button.x /= s;
                            event.button.y /= s;
                            break;
                        case SDL_EVENT_MOUSE_MOTION:
                            event.motion.x /= s;
                            event.motion.y /= s;
                            break;
                        default:
                            break;
                    }
                }
            }

            /*
             * Frames are composed only where something changed. Input,
             * window events and the player's own events can change anything
             * on screen, so the next frame is composed whole; between them
             * only the frame tick arrives, and the widgets report what
             * changes over time themselves.
             */
            if (event.type != SDL_EVENT_USER || event.user.code != RUN_GUI_ITERATION) {
                Widget::damageAll();
                noteInput(); // full frame rate for a while, from this frame on
            }

            switch (event.type) {
            // SDL3: window events are distinct top-level types (no SDL_WINDOWEVENT
            // wrapper). Route the ones that require a window-surface refresh;
            // handleWindowEvent ignores the rest.
            case SDL_EVENT_WINDOW_EXPOSED:
            case SDL_EVENT_WINDOW_RESIZED:
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_SHOWN:
                if (handleWindowEvent(event.window)) {
                    synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
                }
                break;
            case SDL_EVENT_RENDER_DEVICE_RESET:
                if (screen && screen->handleRenderDeviceReset()) {
                    synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
                }
                break;
            case SDL_EVENT_RENDER_TARGETS_RESET:
                if (screen) {
                    screen->handleRenderTargetsReset();
                }
                break;
                // exit if the window is closed
            case SDL_EVENT_QUIT:
                done = true;
                break;

            // Drag-and-drop: SDL brackets a drop with DROPBEGIN/DROPCOMPLETE
            // and delivers one DROPFILE per item in between. Accumulate the
            // batch and commit it on DROPCOMPLETE as a single "Open", so a
            // multi-file drop replaces the playlist once, not once per file.
            case SDL_EVENT_DROP_BEGIN:
                m_dropped_paths.clear();
                break;
            case SDL_EVENT_DROP_POSITION:
                // SDL3: fired continuously while files are dragged over the
                // window. Track the cursor over the open Playlist Manager's list
                // and render the live blue insertion bar; request a repaint so it
                // follows the pointer.
                updateDropIndicator(event.drop.x, event.drop.y);
                synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
                break;
            case SDL_EVENT_DROP_FILE:
                // SDL3: the path is in event.drop.data and is owned by SDL
                // (valid for this event only) — copy it, do not free it. The
                // per-file position is the authoritative drop point, so refresh
                // the target gap from it in case no DROP_POSITION preceded.
                if (event.drop.data) {
                    m_dropped_paths.emplace_back(event.drop.data);
                }
                updateDropIndicator(event.drop.x, event.drop.y);
                break;
            case SDL_EVENT_DROP_TEXT:
                /*
                 * A link dragged from a browser comes as text -- a
                 * text/uri-list, one URI a line -- not as a file. Its http(s)
                 * lines are stations, its file:// lines local paths; anything
                 * else (comments, plain words) is not something to play.
                 */
                if (event.drop.data) {
                    using PsyMP3::Core::Utility::PlaylistText;
                    const std::string text(event.drop.data);
                    size_t pos = 0;
                    while (pos < text.size()) {
                        size_t nl = text.find_first_of("\r\n", pos);
                        if (nl == std::string::npos) nl = text.size();
                        std::string line = text.substr(pos, nl - pos);
                        pos = nl + 1;
                        line.erase(0, line.find_first_not_of(" \t"));
                        line.erase(line.find_last_not_of(" \t") + 1);
                        std::string scheme = line.substr(0, 8);
                        std::transform(scheme.begin(), scheme.end(), scheme.begin(), ::tolower);
                        if (scheme.compare(0, 7, "http://") == 0 || scheme.compare(0, 8, "https://") == 0) {
                            m_dropped_paths.push_back(line);
                        } else if (scheme.compare(0, 7, "file://") == 0) {
                            const std::string path = PlaylistText::fileUriToPath(line);
                            if (!path.empty()) m_dropped_paths.push_back(path);
                        }
                    }
                }
                updateDropIndicator(event.drop.x, event.drop.y);
                break;
            case SDL_EVENT_DROP_COMPLETE:
                openDroppedPaths();
                break;

                // SDL3: native Windows messages (WM_COMMAND from the menu bar
                // and taskbar thumb buttons, TaskbarButtonCreated) are handled
                // in win32MessageHook rather than as SDL_SYSWMEVENT here.

                // check for keypresses
            case SDL_EVENT_KEY_DOWN:
            {
                // SDL3 flattened SDL_Keysym onto the event; build our
                // version-agnostic Keysym from event.key.key / event.key.mod.
                m_swallow_text_input = false;
                done = handleKeyPress(Keysym{event.key.key, event.key.mod});
                break;
            }
            case SDL_EVENT_TEXT_INPUT:
            {
                // An open menu is modal: don't type into a focused text box
                // sitting underneath it, nor the key that a menu just took
                // (a mnemonic that picked an item and closed it).
                if (m_swallow_text_input || MenuBarWidget::anyOpen() ||
                    ContextMenuWidget::anyOpen()) {
                    break;
                }
                TextInputWidget::handleFocusedTextInput(event.text.text);
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            {
                // An open control menu swallows the click that dismisses it:
                // clicking anywhere in PsyMP3 outside the menu (and outside its
                // titlebar icon, whose own toggle closes it) just closes it.
                if (WindowFrameWidget::dismissOpenSystemMenuAt(
                        static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }
                // So does an open menu-bar menu, which is drawn over
                // everything: its bar's titles and menu take the press, and a
                // press anywhere else closes it (an embedded bar — the
                // equalizer's, the Playlist Manager's — would never see a
                // press outside its window).
                if (MenuBarWidget::routeMouseDown(
                        event.button, static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }
                // An open context menu takes the click next: an item's press,
                // or a press anywhere else, which closes it.
                if (ContextMenuWidget::routeMouseDown(
                        event.button, static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }
                // An open combo box list likewise: it takes the click (picking
                // an item, or closing on a click anywhere else) before anything
                // beneath it, and its combo box keeps the focus.
                if (ComboBoxWidget::routeOpenListMouseDown(
                        event.button, static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }

                // Focus is settled once the click has been dispatched (see
                // settleClickFocus), not dropped before it: a click on the
                // focused text field must still find it focused (Shift+click
                // extends its selection), and a click on a dialog's title bar
                // or background must not leave the dialog with no focus.
                const std::array<Widget*, 6> focus_before = focusedControls();
                const int click_x = static_cast<int>(event.button.x);
                const int click_y = static_cast<int>(event.button.y);

                // Dispatch by visual priority: a window-owned mouse capture is
                // authoritative (routed even while a menu is open, so a drag's
                // release is never lost); otherwise the menu bar (topmost) gets
                // first claim, then the floating windows (which consume all
                // in-bounds clicks), then the main widget tree, then the legacy
                // handlers.
                bool handled = false;
                if (windowOwnsMouseCapture()) {
                    handled = handleWindowMouseEvents(event);
                } else if (desktopOwnsMouseCapture()) {
                    // A desktop-tree capture (e.g. seek-bar drag) is just as
                    // authoritative: don't let the menu bar steal its events.
                    handled = m_ui_root->handleMouseDown(event.button, event.button.x, event.button.y);
                } else {
                    if (m_menu_bar && m_menu_bar->handleMouseDown(event.button, event.button.x, event.button.y)) {
                        handled = true;
                    }
                    if (!handled) {
                        handled = handleWindowMouseEvents(event);
                    }
                }
                if (!handled) {
                    if (m_use_widget_mouse_handling && m_ui_root) {
                        handled = m_ui_root->handleMouseDown(event.button, event.button.x, event.button.y);
                    }
                    // Fall back to old handler if the widget tree didn't handle it
                    if (!handled) {
                        handleMouseButtonDown(event.button);
                    }
                }
                settleClickFocus(focus_before, click_x, click_y);
                break;
            }
            case SDL_EVENT_MOUSE_MOTION:
            {
                // Remember where the pointer is (logical coords) so wheel events,
                // which don't carry a position, can be routed to what's under it.
                m_last_mouse_x = event.motion.x;
                m_last_mouse_y = event.motion.y;

                // A normal motion event means no OS drag is in progress (during
                // one, the pointer is grabbed and only DROP_* events arrive), so
                // clear any insertion bar / edge auto-scroll left behind by a
                // drag that exited the window without dropping.
                if (m_pm_drop_gap >= 0) {
                    m_pm_drop_gap = -1;
                    if (m_pm_list) {
                        m_pm_list->setDropIndicator(-1);
                    }
                }

                // An open menu-bar menu, or an open context menu, owns hover.
                if (MenuBarWidget::routeMouseMotion(
                        event.motion, static_cast<int>(event.motion.x), static_cast<int>(event.motion.y))) {
                    break;
                }
                if (ContextMenuWidget::routeMouseMotion(
                        event.motion, static_cast<int>(event.motion.x), static_cast<int>(event.motion.y))) {
                    break;
                }
                // An open combo box list owns hover (and its scrollbar's drag).
                if (ComboBoxWidget::routeOpenListMouseMotion(
                        event.motion, static_cast<int>(event.motion.x), static_cast<int>(event.motion.y))) {
                    break;
                }

                // The legacy seek drag holds no widget capture; keep feeding it
                // directly so moving over a window mid-drag doesn't freeze it.
                if (m_is_dragging && !Widget::getMouseCapturedWidget()) {
                    handleMouseMotion(event.motion);
                    break;
                }

                bool handled = false;
                if (windowOwnsMouseCapture()) {
                    handled = handleWindowMouseEvents(event);
                } else if (desktopOwnsMouseCapture()) {
                    // Feed the captured desktop widget directly; an open menu
                    // must not starve its drag of motion events.
                    handled = m_ui_root->handleMouseMotion(event.motion, event.motion.x, event.motion.y);
                } else {
                    if (m_menu_bar && m_menu_bar->handleMouseMotion(event.motion, event.motion.x, event.motion.y)) {
                        handled = true; // an open menu owns hover
                    }
                    if (!handled) {
                        handled = handleWindowMouseEvents(event);
                    }
                }
                if (!handled) {
                    if (m_use_widget_mouse_handling && m_ui_root) {
                        handled = m_ui_root->handleMouseMotion(event.motion, event.motion.x, event.motion.y);
                    }
                    // Fall back to old handler if the widget tree didn't handle it
                    if (!handled) {
                        handleMouseMotion(event.motion);
                    }
                }
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_UP:
            {
                // An open menu (a menu bar's or a context menu) sees the
                // release first (a release on an item picks it), then an open
                // combo box list: the press that opened it can be released on
                // an item to pick it.
                if (MenuBarWidget::routeMouseUp(
                        event.button, static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }
                if (ContextMenuWidget::routeMouseUp(
                        event.button, static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }
                if (ComboBoxWidget::routeOpenListMouseUp(
                        event.button, static_cast<int>(event.button.x), static_cast<int>(event.button.y))) {
                    break;
                }

                // Complete a legacy seek drag no matter what is under the cursor.
                if (m_is_dragging && !Widget::getMouseCapturedWidget()) {
                    handleMouseButtonUp(event.button);
                    break;
                }

                // The menu bar sees the release first (unless a window-owned
                // capture is active): leaf items activate on mouse-up, so a
                // press-drag-release gesture selects the item under the cursor.
                bool handled = false;
                if (windowOwnsMouseCapture()) {
                    handled = handleWindowMouseEvents(event);
                } else if (desktopOwnsMouseCapture()) {
                    // The captured desktop widget must see its own release, or
                    // its drag state (and the global capture) wedges.
                    handled = m_ui_root->handleMouseUp(event.button, event.button.x, event.button.y);
                } else {
                    if (m_menu_bar && m_menu_bar->handleMouseUp(event.button, event.button.x, event.button.y)) {
                        handled = true;
                    }
                    if (!handled) {
                        handled = handleWindowMouseEvents(event);
                    }
                }
                if (!handled) {
                    if (m_use_widget_mouse_handling && m_ui_root) {
                        handled = m_ui_root->handleMouseUp(event.button, event.button.x, event.button.y);
                    }
                    // Fall back to old handler if the widget tree didn't handle it
                    if (!handled) {
                        handleMouseButtonUp(event.button);
                    }
                }
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL:
            {
                // +1 per notch up / away from the user. Fractions (touchpads,
                // high-resolution wheels) add up to whole notches, so they
                // aren't truncated away; reversing drops what was gathered.
                float y = event.wheel.y;
                if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
                    y = -y;
                }
                if ((y > 0.0f && m_wheel_accum < 0.0f) || (y < 0.0f && m_wheel_accum > 0.0f)) {
                    m_wheel_accum = 0.0f;
                }
                m_wheel_accum += y;
                const int delta = static_cast<int>(m_wheel_accum); // toward zero
                m_wheel_accum -= static_cast<float>(delta);
                if (delta != 0 && ComboBoxWidget::routeOpenListMouseWheel(delta)) {
                    break; // an open combo box list scrolls
                }
                // An open menu owns the mouse, the wheel included: nothing
                // under it (an equalizer slider beneath the Presets menu)
                // may react. Menus don't scroll, so the wheel does nothing.
                if (MenuBarWidget::anyOpen() || ContextMenuWidget::anyOpen()) {
                    break;
                }
                if (delta != 0) {
                    // A window under the cursor gets the wheel (its ListView, if
                    // any, scrolls) and occludes the desktop. Over the main player
                    // interface, the wheel adjusts the volume.
                    if (!handleWindowMouseWheel(m_last_mouse_x, m_last_mouse_y, delta)) {
                        if (delta > 0) volumeUp(); else volumeDown();
                    }
                }
                break;
            }
            case SDL_EVENT_KEY_UP:
            {
                // When PsyMP3 loses keyboard focus, SDL releases every held
                // key with synthetic key-ups, queued before FOCUS_LOST and
                // handled here once focus is already gone. A Space held on a
                // button, checkbox or radio is then abandoned, not committed,
                // as when focus moves within PsyMP3.
                if (!SDL_GetKeyboardFocus()) {
                    ButtonWidget::cancelFocusedKeyPress();
                    CheckboxWidget::cancelFocusedKeyPress();
                    RadioButtonWidget::cancelFocusedKeyPress();
                }
                handleKeyUp(Keysym{event.key.key, event.key.mod});
                break;
            }
            case SDL_EVENT_USER:
            {
                if (event.user.code == AUTOMATED_SKIP_TRACK) {
                    nextTrack();
                } else if (event.user.code == QUIT_APPLICATION) {
                    done = true;
                } else if (event.user.code == RAISE_WINDOW) {
                    // MPRIS Raise: bring the player window to the foreground.
                    if (screen && screen->getWindowHandle()) {
                        SDL_RaiseWindow(screen->getWindowHandle());
                    }
                } else {
                    done = handleUserEvent(event.user);
                }
                break;
            }
            } // end switch (event.type)
            processDeferredDeletions();
            if (done) break;

        } // end of message processing

    } // end main loop
}

/**
 * @brief Performs final cleanup after the event loop exits.
 *
 * Removes the GUI timer, resets Windows taskbar progress, stops audio,
 * logs the clean-exit message, and calls `SDL_Quit()`.
 */
void Player::Cleanup() {
    if (m_app_loop_timer_id) {
        SDL_RemoveTimer(m_app_loop_timer_id);
    }
    if (screen && screen->getWindowHandle()) {
        SDL_StopTextInput(screen->getWindowHandle());  // SDL3: per-window
    }
#ifdef _WIN32
    if (system) system->progressState(TBPF_NOPROGRESS);
    if (system) system->updateProgress(0, 0);
    System::setMainWindow(nullptr);
#endif
    // Quitting during a station's song: it counts if heard long enough.
    scrobbleLiveTitleOnLeaving();
    // A stalled internet radio station would otherwise hold the loader and
    // the decoder in their reads until its stall check gives up, half a
    // minute later, and every join below would wait for it.
    abortInflightLoad();
    /*
     * shutdown(), not abortAll(): the loader may still pick up a queued
     * request before it is told to stop below, and a station it connected to
     * then would be outside the abort and hold its join up.
     */
    PsyMP3::IO::HTTP::HTTPStreamIOHandler::shutdown();
    if (audio) audio->play(false);

    // Stop and join the background threads BEFORE SDL_Quit(): a loader thread
    // finishing a slow load would otherwise call synthesizeUserEvent ->
    // SDL_PushEvent against a torn-down event subsystem (use-after-free inside
    // SDL). ~Player also joins them, but its joinable() guards make that a
    // no-op once we have joined here.
    // Set the flag under m_loader_queue_mutex (see ~Player) to avoid a lost
    // wakeup that would hang this join() at exit.
    {
        std::lock_guard<std::mutex> lock(m_loader_queue_mutex);
        m_loader_active = false;
    }
    m_loader_queue_cv.notify_one();
    if (m_loader_thread.joinable()) {
        m_loader_thread.join();
    }
    if (m_playlist_populator_thread.joinable()) {
        m_playlist_populator_thread.join();
    }

    // Save the session playlist (if the option is on) now that the populator has
    // finished and the playlist is complete, while it's all still alive.
    persistPlaylistOnExit();

    // all is well ;)
    Debug::log("player", "Exited cleanly");
    SDL_Quit();
}

/**
 * @brief The main entry point and run loop for the Player.
 * This function initializes SDL and all major components (display, fonts, UI),
 * starts the main event loop, and handles cleanup on exit.
 * @param args The vector of command-line arguments passed to the application.
 */
void Player::Run(const PlayerOptions& options) {
    if (Initialize(options)) {
        EventLoop();
        Cleanup();
    }
}

/**
 * @brief Sets the player loop mode.
 * This method is thread-safe and dispatches an event to the main thread.
 * @param mode The new loop mode to set.
 */
void Player::setLoopMode(LoopMode mode) {
    synthesizeUserEvent(DO_SET_LOOP_MODE, reinterpret_cast<void*>(static_cast<intptr_t>(mode)), nullptr);
}

/**
 * @brief Gets the current loop mode.
 * This method is thread-safe as m_loop_mode is atomic.
 * @return The current LoopMode.
 */
LoopMode Player::getLoopMode() const {
    return m_loop_mode;
}

// Static member function definitions for automated testing
/**
 * @brief SDL timer callback used in automated testing: skips to the next track.
 *
 * Fires at a fixed interval in automated-test mode. After 5 invocations,
 * removes itself and installs `AutomatedQuitTimer`.
 *
 * @param interval The timer interval in ms.
 * @param param    Pointer to the `Player` instance.
 * @return The interval for the next callback.
 */
Uint32 Player::AutomatedTestTimer(void* param, SDL_TimerID timerID, Uint32 interval) {
    Player* player = static_cast<Player*>(param);
    if (player) {
        player->synthesizeUserEvent(AUTOMATED_SKIP_TRACK, nullptr, nullptr);
        player->m_automated_test_track_count++;
        if (player->m_automated_test_track_count >= 5) { // Skip 5 tracks then quit
            SDL_RemoveTimer(player->m_automated_test_timer_id);
            player->m_automated_test_timer_id = 0;
            player->m_automated_quit_timer_id = SDL_AddTimer(1000, Player::AutomatedQuitTimer, player);
        }
    }
    return interval;
}

/**
 * @brief SDL timer callback used in automated testing: terminates the application.
 *
 * Fires once (after `AutomatedTestTimer` arms it) to synthesise a
 * `QUIT_APPLICATION` event.
 *
 * @param interval The timer interval in ms.
 * @param param    Pointer to the `Player` instance.
 * @return The interval for the next callback.
 */
Uint32 Player::AutomatedQuitTimer(void* param, SDL_TimerID timerID, Uint32 interval) {
    Player* player = static_cast<Player*>(param);
    if (player) {
        player->synthesizeUserEvent(QUIT_APPLICATION, nullptr, nullptr);
    }
    return interval;
}

/**
 * @brief Handles the case where the current track cannot be played.
 *
 * Increments `m_skip_attempts` and requests the next (or previous) track
 * depending on `m_navigation_direction`. Respects `m_loop_mode`. Returns
 * `false` when all tracks have been attempted without success.
 *
 * @return `true` if another track has been requested, `false` if nothing more can be tried.
 */
bool Player::handleUnplayableTrack() {
    if (!playlist || playlist->entries() == 0) {
        return false; // No playlist
    }

    m_skip_attempts++;
    if (m_skip_attempts >= playlist->entries()) {
        // We've tried every track and failed. Give up.
        m_skip_attempts = 0; // Reset for next time
        return false;
    }

    // Advance to the next track in the current direction, following the active
    // play order. Delegating to Playlist::next()/prev() keeps this correct under
    // shuffle — walking getPosition()±1 sequentially would corrupt the shuffle
    // order (setPosition resyncs the shuffle cursor to the sequential slot). The
    // wouldWrap guards honor LoopMode::None at the ends of the order.
    if (m_navigation_direction > 0) {
        // Moving forward
        if (m_loop_mode != LoopMode::All && playlist->advanceWouldWrap(1)) {
            m_skip_attempts = 0;
            return false; // End of playlist in LoopMode::None - stop
        }
        requestTrackLoad(playlist->next());
    } else {
        // Moving backward
        if (m_loop_mode != LoopMode::All && playlist->retreatWouldWrap()) {
            m_skip_attempts = 0;
            return false; // Beginning of playlist in LoopMode::None - stop
        }
        requestTrackLoad(playlist->prev());
    }

    return true; // Continue trying
}

bool Player::handleWindowEvent(const SDL_WindowEvent& event)
{
    if (!screen) {
        return false;
    }

    return screen->handleWindowEvent(event);
}

/**
 * @brief Begins startup playback: at the restored session index if one is
 * armed, else at position 0.
 *
 * Used at startup (after a `START_FIRST_TRACK` event). Unreadable entries are
 * skipped by the async load-failure path.
 *
 * @return `true` if a track load was requested.
 */
bool Player::findFirstPlayableTrack() {
    if (!playlist || playlist->entries() == 0) {
        return false; // No playlist
    }

    // Session restore: resume at the index the previous session shut down on
    // (clamped - the reloaded playlist may be shorter than the saved index).
    // One-shot: later replays of START_FIRST_TRACK start from 0 as before.
    long start = 0;
    if (m_restore_session_track >= 0) {
        start = std::clamp(m_restore_session_track, 0L,
                           static_cast<long>(playlist->entries()) - 1);
        m_restore_session_track = -1;
        Debug::log("player", "Session restore: starting at playlist index ", start);
    }

    // Start loading the entry asynchronously rather than probing each entry
    // with a synchronous MediaFile::open() on the main thread. The old loop
    // blocked the GUI for one connect/probe timeout per dead leading entry
    // (dead http:// streams, stale NFS mounts) and opened the accepted track
    // twice. The background loader opens off-thread; if the entry is
    // unplayable, handleTrackLoadFailureEvent -> handleUnplayableTrack advances
    // to the next entry and retries, exhausting to a clean stop if none play.
    m_navigation_direction = 1;
    m_skip_attempts = 0;
    playlist->setPosition(start);
    requestTrackLoad(playlist->getTrack(start));
    return true;
}

/**
 * @brief Renders all floating windows in z-order.
 */
void Player::renderWindows()
{
    // Sort windows by z-order (lowest to highest)
    std::vector<WindowFrameWidget*> sorted_windows;
    
    size_t capacity_needed = m_random_windows.size();
    if (m_test_window_h) capacity_needed++;
    if (m_test_window_b) capacity_needed++;
    if (m_test_window_p) capacity_needed++;
    sorted_windows.reserve(capacity_needed);

    if (m_test_window_h) {
        sorted_windows.push_back(m_test_window_h.get());
    }

    if (m_test_window_b) {
        sorted_windows.push_back(m_test_window_b.get());
    }

    if (m_test_window_p) {
        sorted_windows.push_back(m_test_window_p.get());
    }

    // Add all random windows
    sorted_windows.reserve(sorted_windows.size() + m_random_windows.size());
    for (const auto& window : m_random_windows) {
        sorted_windows.push_back(window.get());
    }

    std::sort(sorted_windows.begin(), sorted_windows.end(),
              [](const WindowFrameWidget* a, const WindowFrameWidget* b) {
                  return a->getZOrder() < b->getZOrder();
              });
    
    // Render windows in z-order
    for (auto* window : sorted_windows) {
        window->BlitTo(*screen);
    }
}

/**
 * @brief Handles mouse events for windows.
 * @param event The SDL event to handle
 * @return true when a window consumed the event (it was dispatched to a window
 *         that holds the mouse capture, or it landed within a window's bounds —
 *         windows occlude whatever is beneath them, so an in-bounds event is
 *         consumed even if no inner widget claimed it).
 */
bool Player::handleWindowMouseEvents(const SDL_Event& event)
{
    // Create list of windows sorted by z-order (highest first for event handling)
    std::vector<WindowFrameWidget*> sorted_windows;
    
    size_t capacity_needed = m_random_windows.size();
    if (m_test_window_h) capacity_needed++;
    if (m_test_window_b) capacity_needed++;
    if (m_test_window_p) capacity_needed++;
    sorted_windows.reserve(capacity_needed);

    if (m_test_window_h) {
        sorted_windows.push_back(m_test_window_h.get());
    }

    if (m_test_window_b) {
        sorted_windows.push_back(m_test_window_b.get());
    }

    if (m_test_window_p) {
        sorted_windows.push_back(m_test_window_p.get());
    }

    // Add all random windows
    sorted_windows.reserve(sorted_windows.size() + m_random_windows.size());
    for (const auto& window : m_random_windows) {
        sorted_windows.push_back(window.get());
    }

    std::sort(sorted_windows.begin(), sorted_windows.end(),
              [](const WindowFrameWidget* a, const WindowFrameWidget* b) {
                  return a->getZOrder() > b->getZOrder();
              });
    
    bool handled_any_window = false;
    Widget* captured = Widget::getMouseCapturedWidget();

    // Handle events for windows (front to back)
    for (auto* window : sorted_windows) {
        if (!window) continue;

        Rect window_rect = window->getPos();
        int mouse_x = 0, mouse_y = 0;

        // Get mouse coordinates based on event type
        if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
            mouse_x = event.button.x;
            mouse_y = event.button.y;
        } else if (event.type == SDL_EVENT_MOUSE_MOTION) {
            mouse_x = event.motion.x;
            mouse_y = event.motion.y;
        } else {
            continue;
        }

        // Check if this window has mouse capture or if mouse is within window bounds
        bool has_capture = widgetBelongsToWindow(captured, window);

        // A capture held OUTSIDE the window system (e.g. the main UI's progress
        // bar mid-drag) must keep receiving events; windows must not occlude it.
        if (captured && !has_capture) {
            continue;
        }

        bool in_bounds = (mouse_x >= window_rect.x() && mouse_x < window_rect.x() + window_rect.width() &&
                         mouse_y >= window_rect.y() && mouse_y < window_rect.y() + window_rect.height());

        if (has_capture || in_bounds) {
            int relative_x = mouse_x - window_rect.x();
            int relative_y = mouse_y - window_rect.y();

            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                window->handleMouseDown(event.button, relative_x, relative_y);
            } else if (event.type == SDL_EVENT_MOUSE_MOTION) {
                window->handleMouseMotion(event.motion, relative_x, relative_y);
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                window->handleMouseUp(event.button, relative_x, relative_y);
            }

            // Consume regardless of whether an inner widget claimed it: the
            // topmost window at this point occludes everything beneath, so the
            // event must not fall through to lower windows, the main UI, or the
            // legacy handlers (e.g. the seek-bar hitbox).
            handled_any_window = true;
            break;
        }
    }

    if (event.type == SDL_EVENT_MOUSE_MOTION && !handled_any_window && captured == nullptr) {
        WindowFrameWidget::restoreDefaultCursor();
    }

    return handled_any_window;
}

bool Player::handleWindowMouseWheel(int mouse_x, int mouse_y, int delta)
{
    // Front-to-back: the topmost window under the cursor gets the wheel and
    // occludes the desktop beneath it (whether or not an inner widget scrolls).
    std::vector<WindowFrameWidget*> windows;
    if (m_test_window_h) windows.push_back(m_test_window_h.get());
    if (m_test_window_b) windows.push_back(m_test_window_b.get());
    if (m_test_window_p) windows.push_back(m_test_window_p.get());
    for (const auto& w : m_random_windows) windows.push_back(w.get());

    std::sort(windows.begin(), windows.end(),
              [](const WindowFrameWidget* a, const WindowFrameWidget* b) {
                  return a->getZOrder() > b->getZOrder();
              });

    for (auto* window : windows) {
        if (!window) continue;
        Rect r = window->getPos();
        if (mouse_x >= r.x() && mouse_x < r.x() + r.width() &&
            mouse_y >= r.y() && mouse_y < r.y() + r.height()) {
            window->handleMouseWheel(delta, mouse_x - r.x(), mouse_y - r.y());
            return true; // occlude the desktop
        }
    }
    return false;
}

/**
 * @brief Whether the widget currently holding the mouse capture lives in the
 *        desktop widget tree (m_ui_root) rather than a floating window.
 *
 * Such a capture is just as authoritative as a window-owned one: its motion
 * and release events must not be intercepted by the menu bar, or the drag
 * (e.g. seek-bar scrubbing) is starved of its release and wedges.
 */
bool Player::desktopOwnsMouseCapture() const
{
    Widget* captured = Widget::getMouseCapturedWidget();
    if (!captured || !m_ui_root) return false;
    for (Widget* w = captured; w; w = w->getParent()) {
        if (w == m_ui_root) return true;
    }
    return false;
}

/**
 * @brief Whether the widget currently holding the mouse capture lives inside
 *        one of the Player-managed floating windows.
 */
bool Player::windowOwnsMouseCapture() const
{
    Widget* captured = Widget::getMouseCapturedWidget();
    if (!captured) return false;
    if (m_test_window_h && widgetBelongsToWindow(captured, m_test_window_h.get())) return true;
    if (m_test_window_b && widgetBelongsToWindow(captured, m_test_window_b.get())) return true;
    if (m_test_window_p && widgetBelongsToWindow(captured, m_test_window_p.get())) return true;
    for (const auto& window : m_random_windows) {
        if (widgetBelongsToWindow(captured, window.get())) return true;
    }
    return false;
}

/**
 * @brief Toggles the test window H (the H key) with the Win3 control demo
 *        content.
 */
void Player::toggleTestWindowH()
{
    if (m_test_window_h) {
        // Close the window. Deferred, as its own close button does: the key
        // can arrive while one of its widgets is mid-event.
        deferWidgetDeletion(std::move(m_test_window_h));
        m_test_window_h = nullptr;
        showToast("Test Window H: Closed");
    } else {
        // Open the window using the same WindowFrameWidget path as the other test windows,
        // but preserve H's normal resizable window behavior.
        m_test_window_h = std::make_unique<WindowFrameWidget>(340, 222, "H", font.get());
        m_test_window_h->setMinimizable(false);
        m_test_window_h->setMaximizable(false);
        m_test_window_h->setClientArea(createTestWindowHClient(font.get()));
        m_test_window_h->refresh();
        
        // Only set position, keep the calculated size from refresh
        Rect calculated_size = m_test_window_h->getPos();
        // Twice the old width, grown leftward: the right edge stays where it was.
        m_test_window_h->setPos(Rect(264, 72, calculated_size.width(), calculated_size.height()));
        
        // Set up drag callbacks
        m_test_window_h->setOnDrag([this](int dx, int dy) {
            Rect current_pos = m_test_window_h->getPos();
            current_pos.x(current_pos.x() + dx);
            current_pos.y(current_pos.y() + dy);
            m_test_window_h->setPos(current_pos);
        });
        
        m_test_window_h->setOnDragStart([this]() {
            m_test_window_h->bringToFront();
        });
        
        // Set up window control callbacks
        m_test_window_h->setOnClose([this]() {
            if (m_test_window_h) {
                deferWidgetDeletion(std::move(m_test_window_h));
                m_test_window_h = nullptr;
            }
            showToast("H Window: Closed");
        });
        
        m_test_window_h->setOnMinimize([this]() {
            showToast("H Window: Minimized");
        });
        
        m_test_window_h->setOnMaximize([this]() {
            showToast("H Window: Maximized");
        });
        
        m_test_window_h->setOnControlMenu([this]() {
            showToast("H Window: Control Menu");
        });
        
        m_test_window_h->setOnResize([this](int new_width, int new_height) {
            // The list view keeps its 130px height while it fits, and shrinks
            // with the window past that, keeping 10px between its bottom and
            // the window's (it never grows past 130).
            if (Widget* client = m_test_window_h ? m_test_window_h->getClientArea() : nullptr) {
                for (const auto& child : client->getChildren()) {
                    if (auto* list = dynamic_cast<ListViewWidget*>(child.get())) {
                        const Rect lp = list->getPos();
                        const int height = std::max(1, std::min(130, new_height - 10 - lp.y()));
                        if (height != lp.height()) {
                            list->resize(lp.width(), height);
                        }
                        break;
                    }
                }
            }
            showToast("H Window: Resized to " + std::to_string(new_width) + "x" + std::to_string(new_height));
        });
        
        showToast("H Window: Opened");
    }
}

void Player::togglePlaylistManager()
{
    if (m_test_window_p) {
        deferWidgetDeletion(std::move(m_test_window_p));
        m_test_window_p = nullptr;
        m_pm_list = nullptr;
        m_pm_drop_gap = -1;
        m_pm_gap_to_track = nullptr;
        showToast("Playlist Manager: Closed");
        return;
    }

    // Narrow window: three edit buttons per row, so it needs far less width than
    // the old single five-button row. Extra height covers the second button row.
    const int client_w = 280;
    const int client_h = 320;

    m_test_window_p = std::make_unique<WindowFrameWidget>(client_w, client_h, "Playlist Manager", font.get());
    m_test_window_p->setMinimizable(false); // no minimize; maximize/restore stays
    // At 150px tall the list keeps about three rows, and room for its
    // scrollbar's arrows and thumb (the bar, margins and two button rows take
    // the other 96px).
    m_test_window_p->setMinClientSize(0, 150);

    auto client = std::make_unique<PlaylistManagerClient>(client_w, client_h, font.get(), this);
    PlaylistManagerClient* client_ptr = client.get();
    m_pm_list = client_ptr->list();  // for the external-drop insertion bar
    m_pm_drop_gap = -1;
    m_pm_gap_to_track = [client_ptr](int gap) { return client_ptr->playlistIndexForGap(gap); };
    m_test_window_p->setClientArea(std::move(client));
    m_test_window_p->refresh();

    Rect calculated_size = m_test_window_p->getPos();
    m_test_window_p->setPos(Rect(180, 52, calculated_size.width(), calculated_size.height()));

    m_test_window_p->setOnDrag([this](int dx, int dy) {
        Rect current_pos = m_test_window_p->getPos();
        current_pos.x(current_pos.x() + dx);
        current_pos.y(current_pos.y() + dy);
        m_test_window_p->setPos(current_pos);
    });

    m_test_window_p->setOnDragStart([this]() {
        m_test_window_p->bringToFront();
    });

    m_test_window_p->setOnClose([this]() {
        if (m_test_window_p) {
            deferWidgetDeletion(std::move(m_test_window_p));
            m_test_window_p = nullptr;
        }
        m_pm_list = nullptr;
        m_pm_drop_gap = -1;
        m_pm_gap_to_track = nullptr;
        showToast("Playlist Manager: Closed");
    });

    // Re-flow the list and button row whenever the frame is resized.
    m_test_window_p->setOnResize([client_ptr](int new_width, int new_height) {
        client_ptr->layout(new_width, new_height);
    });

    showToast("Playlist Manager: Opened");
}

void Player::applyEqStateToAudio()
{
    if (!audio) return;
    for (int i = 0; i < Equalizer::kNumBands; ++i)
        audio->setEqBandGain(i, m_eq_gains[i]);
    audio->setEqEnabled(m_eq_enabled);
}

namespace {
std::string settingsFilePath()
{
    return System::getStoragePath().to8Bit(true) + "/psymp3.conf";
}

// Parse a full numeric token; rejects prefix garbage the way the .psymp3eq
// loader does.
bool parseSettingDouble(const std::string& s, double& out)
{
    try {
        size_t used = 0;
        double v = std::stod(s, &used);
        if (used == s.size()) { out = v; return true; }
    } catch (const std::exception&) {}
    return false;
}
} // namespace

void Player::loadSettings()
{
    std::ifstream f(System::pathFromUtf8(settingsFilePath()));
    if (!f) {
        return; // first run: keep defaults
    }

    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        if (!value.empty() && value.back() == '\r') value.pop_back();

        double v = 0.0;
        if (key == "volume") {
            if (parseSettingDouble(value, v))
                m_volume = static_cast<float>(std::clamp(v, 0.0, 1.0));
        } else if (key == "eq_enabled") {
            m_eq_enabled = (value == "1" || value == "true");
        } else if (key == "shuffle") {
            m_pending_shuffle = (value == "1" || value == "true");
        } else if (key == "avoid_dupes") {
            m_pending_avoid_dupes = (value == "1" || value == "true");
        } else if (key == "loop_mode") {
            int m = 0;
            if (parseSettingDouble(value, v)) m = static_cast<int>(v);
            m_pending_loop_mode = (m == static_cast<int>(LoopMode::One))  ? LoopMode::One
                                : (m == static_cast<int>(LoopMode::All))  ? LoopMode::All
                                                                          : LoopMode::None;
        } else if (key == "persist_playlist") {
            m_persist_playlist = (value == "1" || value == "true");
        } else if (key == "discord_presence") {
            m_discord_presence = (value == "1" || value == "true");
        } else if (key == "session_track") {
            if (parseSettingDouble(value, v) && v >= 0) {
                m_session_track = static_cast<long>(v);
            }
        } else if (key == "show_debug") {
            m_show_debug = (value == "1" || value == "true");
        } else if (key == "show_lyrics") {
            m_show_lyrics = (value == "1" || value == "true");
        } else if (key == "album_art_mode") {
            m_album_art_mode = (value == "1" || value == "true");
        } else if (key == "power_saver") {
            m_power_saver = (value == "1" || value == "true");
        } else if (key == "zoom") {
            if (parseSettingDouble(value, v)) {
                m_pending_scale = (static_cast<int>(v) >= 2) ? 2 : 1;
            }
        } else if (key == "target_fps") {
            if (parseSettingDouble(value, v)) {
                // 0 = Unlimited (self-driving GUI loop, see applyTargetFps).
                applyTargetFps(std::clamp(static_cast<int>(v), 0, 1000));
            }
        } else if (key.rfind("eq_band_", 0) == 0) {
            try {
                size_t used = 0;
                int band = std::stoi(key.substr(8), &used);
                if (used == key.size() - 8 && band >= 0 &&
                    band < static_cast<int>(m_eq_gains.size()) &&
                    parseSettingDouble(value, v)) {
                    m_eq_gains[band] = static_cast<float>(std::clamp(
                        v, static_cast<double>(Equalizer::kMinGainDb),
                           static_cast<double>(Equalizer::kMaxGainDb)));
                }
            } catch (const std::exception&) {
                // Malformed band index: skip the line.
            }
        }
    }
    applyFrameRate(); // power_saver may follow target_fps in the file
    Debug::log("player", "Settings loaded: volume=", m_volume, ", eq_enabled=", m_eq_enabled);
}

void Player::saveSettings() const
{
    System::createStoragePath();
    std::ofstream f(System::pathFromUtf8(settingsFilePath()), std::ios::out | std::ios::trunc);
    if (!f) {
        Debug::log("player", "Failed to write settings file: ", settingsFilePath());
        return;
    }
    f << "# PsyMP3 settings\n";
    f << "volume=" << m_volume << "\n";
    f << "eq_enabled=" << (m_eq_enabled ? 1 : 0) << "\n";
    f << "zoom=" << (screen ? screen->getLogicalScale() : m_pending_scale) << "\n";
    f << "target_fps=" << m_target_fps << "\n";
    // Playback options. getShuffle() reads the live playlist when present, else
    // falls back to the value we loaded (persisted here even before playback).
    f << "shuffle=" << (getShuffle() ? 1 : 0) << "\n";
    f << "avoid_dupes=" << (getAvoidDupes() ? 1 : 0) << "\n";
    f << "loop_mode=" << static_cast<int>(getLoopMode()) << "\n";
    f << "persist_playlist=" << (m_persist_playlist ? 1 : 0) << "\n";
    // Where the user was in the playlist. Read live at save time so the
    // shutdown-path save (Player dtor, playlist still alive) records the final
    // position; a settings save with no playlist keeps the loaded value.
    f << "session_track=" << (playlist ? playlist->getPosition() : m_session_track) << "\n";
    f << "show_debug=" << (m_show_debug ? 1 : 0) << "\n";
    f << "show_lyrics=" << (m_show_lyrics ? 1 : 0) << "\n";
    f << "album_art_mode=" << (m_album_art_mode ? 1 : 0) << "\n";
    f << "power_saver=" << (m_power_saver ? 1 : 0) << "\n";
    f << "discord_presence=" << (m_discord_presence ? 1 : 0) << "\n";
    for (size_t i = 0; i < m_eq_gains.size(); ++i)
        f << "eq_band_" << i << "=" << m_eq_gains[i] << "\n";
}

std::string Player::sessionPlaylistPath() const
{
    return System::getStoragePath().to8Bit(true) + "/session.m3u8";
}

void Player::persistPlaylistOnExit()
{
    // Save the current playlist for the next launch, once, if the option is on.
    if (m_session_playlist_saved || !m_persist_playlist || !playlist) {
        return;
    }
    m_session_playlist_saved = true;
    if (playlist->entries() > 0) {
        playlist->savePlaylist(TagLib::String(sessionPlaylistPath(), TagLib::String::UTF8));
        Debug::log("player", "Persisted session playlist (", playlist->entries(), " entries)");
    }
}

void Player::togglePersistPlaylist()
{
    m_persist_playlist = !m_persist_playlist;
    saveSettings(); // persist the setting itself immediately
    showToast(m_persist_playlist ? "Persist Playlist: On" : "Persist Playlist: Off");
}

void Player::applyDebugLabels()
{
    if (m_show_debug) {
        char decay_buf[24];
        snprintf(decay_buf, sizeof(decay_buf), "decay = %.1f", decayfactor);
        m_labels.at("scale")->setText("log scale = " + std::to_string(scalefactor));
        m_labels.at("decay")->setText(decay_buf);
        m_labels.at("fft_mode")->setText("FFT Mode: " + fft->getFFTModeName());
        // The FPS label repopulates on its next one-second measurement tick.
    } else {
        m_labels.at("scale")->setText("");
        m_labels.at("decay")->setText("");
        m_labels.at("fft_mode")->setText("");
        m_labels.at("fps")->setText("");
    }
}

namespace {
// Depth-first walk of a widget subtree collecting the focusable controls in
// creation order — which is the tab order, like resource order in Windows.
void collectFocusables(Widget* root, std::vector<Widget*>& out)
{
    for (const auto& child : root->getChildren()) {
        Widget* c = child.get();
        if (auto* b = dynamic_cast<ButtonWidget*>(c)) {
            if (b->isFocusable()) out.push_back(c);
        } else if (auto* r = dynamic_cast<RadioButtonWidget*>(c)) {
            // A radio group is one tab stop, on its selected button.
            if (r->isEnabled() && r->isGroupTabStop()) out.push_back(c);
        } else if (dynamic_cast<ListViewWidget*>(c) || dynamic_cast<TextInputWidget*>(c) ||
                   dynamic_cast<ComboBoxWidget*>(c) || dynamic_cast<CheckboxWidget*>(c)) {
            // A disabled control is no tab stop.
            if (c->isEnabled()) out.push_back(c);
        }
        collectFocusables(c, out);
    }
}
} // namespace

bool Player::focusNextWidget(bool backwards)
{
    WindowFrameWidget* win = WindowFrameWidget::activeWindow();
    if (!win || !win->getClientArea()) {
        return false;
    }
    std::vector<Widget*> order;
    collectFocusables(win->getClientArea(), order);
    if (order.empty()) {
        return false;
    }

    Widget* current = nullptr;
    if (ButtonWidget::focusedWidget())         current = ButtonWidget::focusedWidget();
    else if (ListViewWidget::focusedWidget())  current = ListViewWidget::focusedWidget();
    else if (TextInputWidget::focusedWidget()) current = TextInputWidget::focusedWidget();
    else if (ComboBoxWidget::focusedWidget())  current = ComboBoxWidget::focusedWidget();
    else if (CheckboxWidget::focusedWidget())  current = CheckboxWidget::focusedWidget();
    else if (RadioButtonWidget::focusedWidget()) current = RadioButtonWidget::focusedWidget();

    const int n = static_cast<int>(order.size());
    int idx = -1;
    for (int i = 0; i < n; ++i) {
        if (order[i] == current) { idx = i; break; }
    }
    // Nothing focused (or focus in another window): start at an end.
    const int next = (idx < 0) ? (backwards ? n - 1 : 0)
                               : (idx + (backwards ? n - 1 : 1)) % n;

    focusWidget(order[next]);
    return true;
}

std::array<Widget*, 6> Player::focusedControls()
{
    return {ButtonWidget::focusedWidget(), ListViewWidget::focusedWidget(),
            TextInputWidget::focusedWidget(), ComboBoxWidget::focusedWidget(),
            CheckboxWidget::focusedWidget(), RadioButtonWidget::focusedWidget()};
}

void Player::settleClickFocus(const std::array<Widget*, 6>& before, int x, int y)
{
    // Read afresh: the click may have destroyed a control, and destruction
    // clears its class's pointer, so these are all alive.
    const std::array<Widget*, 6> after = focusedControls();

    Widget* keep = nullptr;
    for (size_t i = 0; i < after.size(); ++i) {
        if (after[i] && after[i] != before[i]) {
            keep = after[i]; // the click focused this control
        }
    }
    if (!keep) {
        // Nothing took focus: a control still focused keeps it if the click
        // landed in its window, which the click left active (a click on an
        // overlapping window would have activated that one instead).
        for (Widget* w : after) {
            if (!w) {
                continue;
            }
            Widget* top = w;
            while (top->getParent()) {
                top = top->getParent();
            }
            auto* frame = dynamic_cast<WindowFrameWidget*>(top);
            if (frame && frame == WindowFrameWidget::activeWindow() && frame->getPos().contains(x, y)) {
                keep = w;
            }
            break;
        }
    }

    if (after[0] && after[0] != keep) ButtonWidget::clearFocusedWidget();
    if (after[1] && after[1] != keep) ListViewWidget::clearFocusedWidget();
    if (after[2] && after[2] != keep) TextInputWidget::clearFocusedWidget();
    if (after[3] && after[3] != keep) ComboBoxWidget::clearFocusedWidget();
    if (after[4] && after[4] != keep) CheckboxWidget::clearFocusedWidget();
    if (after[5] && after[5] != keep) RadioButtonWidget::clearFocusedWidget();
}

void Player::focusWidget(Widget* target)
{
    // Clearing the combo box's focus also closes its list, if open; a choice
    // made in it from the keyboard has already been applied.
    TextInputWidget::clearFocusedWidget();
    ListViewWidget::clearFocusedWidget();
    ButtonWidget::clearFocusedWidget();
    ComboBoxWidget::clearFocusedWidget();
    CheckboxWidget::clearFocusedWidget();
    RadioButtonWidget::clearFocusedWidget();
    if (auto* b = dynamic_cast<ButtonWidget*>(target)) {
        b->takeFocus();
    } else if (auto* l = dynamic_cast<ListViewWidget*>(target)) {
        l->takeFocus();
    } else if (auto* t = dynamic_cast<TextInputWidget*>(target)) {
        t->takeFocus();
    } else if (auto* c = dynamic_cast<ComboBoxWidget*>(target)) {
        c->takeFocus();
    } else if (auto* k = dynamic_cast<CheckboxWidget*>(target)) {
        k->takeFocus();
    } else if (auto* r = dynamic_cast<RadioButtonWidget*>(target)) {
        r->takeFocus();
    }
}

namespace {
// The enabled target of the first label under `root` whose mnemonic is `key`.
Widget* findMnemonicTarget(Widget* root, int key)
{
    for (const auto& child : root->getChildren()) {
        Widget* c = child.get();
        if (auto* label = dynamic_cast<Label*>(c)) {
            Widget* target = label->mnemonicTarget();
            if (target && target->isEnabled() && label->mnemonicKey() == key) {
                return target;
            }
        }
        if (Widget* found = findMnemonicTarget(c, key)) {
            return found;
        }
    }
    return nullptr;
}
} // namespace

bool Player::focusMnemonicTarget(int key)
{
    WindowFrameWidget* win = WindowFrameWidget::activeWindow();
    if (!win || !win->getClientArea()) {
        return false;
    }
    Widget* target = findMnemonicTarget(win->getClientArea(), key);
    if (!target) {
        return false;
    }
    focusWidget(target);
    return true;
}

bool Player::activateDefaultButton()
{
    WindowFrameWidget* win = WindowFrameWidget::activeWindow();
    if (!win || !win->getClientArea()) {
        return false;
    }
    std::vector<Widget*> order;
    collectFocusables(win->getClientArea(), order);
    for (Widget* w : order) {
        if (auto* b = dynamic_cast<ButtonWidget*>(w)) {
            if (b->isDefault()) {
                b->activate();
                return true;
            }
        }
    }
    return false;
}

void Player::toggleShowDebug()
{
    m_show_debug = !m_show_debug;
    saveSettings(); // persist the setting itself immediately
    applyDebugLabels();
    showToast(m_show_debug ? "Show Debug: On" : "Show Debug: Off");
}

// Client area for Settings -> "Last.fm Credentials...": username and masked
// password fields, an authentication-status readout, and OK / Cancel / Test.
// Test runs the blocking handshake on a detached worker thread that owns only
// a shared result block, so closing the dialog mid-test is safe; the readout
// is refreshed from the per-frame blit tick.
class LastFmCredentialsClient : public LayoutWidget {
public:
    static constexpr int kWidth = 280;
    static constexpr int kHeight = 128;

    LastFmCredentialsClient(Font* font, const std::string& initial_username,
                            bool has_saved_password)
        : LayoutWidget(kWidth, kHeight, false)
        , m_font(font)
    {
        // The window frame force-fills the client surface white on refresh.
        setBackgroundColor(255, 255, 255);

        const SDL_Color black{0, 0, 0, 255};
        const SDL_Color white{255, 255, 255, 255};

        auto user_label = std::make_unique<Label>(
            font, Rect(10, 12, 70, 14), TagLib::String("Username:"), black, white);
        addChild(std::move(user_label));

        auto user_input = std::make_unique<TextInputWidget>(184, 20, font,
            TagLib::String(initial_username, TagLib::String::UTF8));
        m_username = user_input.get();
        user_input->setPos(Rect(86, 8, 184, 20));
        addChild(std::move(user_input));

        auto pass_label = std::make_unique<Label>(
            font, Rect(10, 40, 70, 14), TagLib::String("Password:"), black, white);
        addChild(std::move(pass_label));

        auto pass_input = std::make_unique<TextInputWidget>(184, 20, font);
        m_password = pass_input.get();
        pass_input->setPos(Rect(86, 36, 184, 20));
        pass_input->setPasswordMode(true);
        pass_input->setPlaceholder(TagLib::String(
            has_saved_password ? "(unchanged)" : "(not set)"));
        addChild(std::move(pass_input));

        auto status = std::make_unique<Label>(
            font, Rect(10, 64, kWidth - 20, 14),
            TagLib::String("Status: not tested"), black, white);
        m_status = status.get();
        addChild(std::move(status));

        const int bw = 80, bh = 24, gap = 8;
        int x = kWidth - 10 - (3 * bw + 2 * gap);
        auto make_button = [&](const char* label, std::function<void()> on_click,
                               bool is_default) {
            auto b = std::make_unique<ButtonWidget>(bw, bh);
            b->setText(TagLib::String(label), m_font);
            b->setPos(Rect(x, 92, bw, bh));
            b->setDefault(is_default);
            b->setOnClick(std::move(on_click));
            x += bw + gap;
            addChild(std::move(b));
        };
        make_button("OK", [this] {
            if (m_on_save) m_on_save(usernameText(), passwordText());
        }, true);
        make_button("Cancel", [this] {
            if (m_on_cancel) m_on_cancel();
        }, false);
        make_button("Test", [this] { startTest(); }, false);
    }

    void setOnSave(std::function<void(const std::string&, const std::string&)> cb) {
        m_on_save = std::move(cb);
    }
    void setOnCancel(std::function<void()> cb) { m_on_cancel = std::move(cb); }

    void recursiveBlitTo(Surface& target, const Rect& parent_absolute_pos) override
    {
        pollTestResult(); // pick up a finished worker once per frame
        LayoutWidget::recursiveBlitTo(target, parent_absolute_pos);
    }

private:
    using TestState = LastFmTestState; // hoisted to file scope for the reaper

    std::string usernameText() const { return m_username->getText().to8Bit(true); }
    std::string passwordText() const { return m_password->getText().to8Bit(true); }

    void startTest()
    {
        if (m_test_state) {
            return; // one test at a time
        }
        // A previous dialog's worker may still be inside its 10s network
        // handshake; starting another would orphan its joinable handle.
        if (auto previous = s_lastfm_test_state.lock()) {
            std::lock_guard<std::mutex> lock(previous->mutex);
            if (!previous->done) {
                m_status->setText(TagLib::String("Status: a test is still running..."));
                return;
            }
        }
        if (s_lastfm_test_worker.joinable()) {
            s_lastfm_test_worker.join(); // finished (checked above); reap it
        }
        m_status->setText(TagLib::String("Status: testing..."));
        auto state = std::make_shared<TestState>();
        m_test_state = state;
        s_lastfm_test_state = state;
        // The worker owns only the shared state block, never `this`, so the
        // dialog can be closed while the handshake is still in flight. It is
        // kept joinable (not detached) so Player teardown can join it —
        // a worker running past main() races curl/OpenSSL static teardown.
        s_lastfm_test_worker =
            std::thread([state, user = usernameText(), pass = passwordText()]() mutable {
            std::string result = LastFM::testCredentials(user, pass);
            OPENSSL_cleanse(&pass[0], pass.empty() ? 0 : pass.length());
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = std::move(result);
            state->done = true;
        });
    }

    void pollTestResult()
    {
        if (!m_test_state) {
            return;
        }
        std::string result;
        {
            std::lock_guard<std::mutex> lock(m_test_state->mutex);
            if (!m_test_state->done) {
                return;
            }
            result = m_test_state->result;
        }
        m_test_state.reset();
        m_status->setText(TagLib::String("Status: " + result, TagLib::String::UTF8));
    }

    Font* m_font;
    TextInputWidget* m_username = nullptr;
    TextInputWidget* m_password = nullptr;
    Label* m_status = nullptr;
    std::shared_ptr<TestState> m_test_state;
    std::function<void(const std::string&, const std::string&)> m_on_save;
    std::function<void()> m_on_cancel;
};

void Player::toggleLastFmCredentialsWindow()
{
    if (m_lastfm_creds_window) {
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_lastfm_creds_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_lastfm_creds_window = nullptr;
        return;
    }

    auto client = std::make_unique<LastFmCredentialsClient>(
        font.get(),
        m_lastfm ? m_lastfm->getUsername() : std::string(),
        m_lastfm && m_lastfm->isConfigured());

    auto close_window = [this] {
        if (!m_lastfm_creds_window) return;
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_lastfm_creds_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_lastfm_creds_window = nullptr;
    };

    client->setOnSave([this, close_window](const std::string& user, const std::string& pass) {
        const std::string old_user = m_lastfm ? m_lastfm->getUsername() : std::string();
        // Destroy the old scrobbler FIRST: its worker thread rewrites
        // lastfm.conf when authentication succeeds, and destruction joins it —
        // writing the new credentials before that join could get clobbered.
        m_lastfm.reset();
        saveLastFmCredentials(user, pass);
        // Recreate so the new credentials apply immediately: destruction
        // persisted any pending scrobbles, construction reloads config+cache.
        m_lastfm = std::make_unique<LastFM>();
        showToast("Last.fm: Credentials saved");
        close_window();
    });
    client->setOnCancel(close_window);

    const int cw = LastFmCredentialsClient::kWidth;
    const int ch = LastFmCredentialsClient::kHeight;
    auto frame = std::make_unique<WindowFrameWidget>(cw, ch, "Last.fm Credentials", font.get());
    frame->setResizable(false);
    frame->setMinimizable(false);
    frame->setMaximizable(false);
    frame->setClientArea(std::move(client));
    frame->refresh();
    Rect sz = frame->getPos();
    frame->setPos(Rect(60, 60, sz.width(), sz.height()));

    WindowFrameWidget* fp = frame.get();
    m_lastfm_creds_window = fp;
    frame->setOnDrag([fp](int dx, int dy) {
        Rect p = fp->getPos(); p.x(p.x() + dx); p.y(p.y() + dy); fp->setPos(p);
    });
    frame->setOnDragStart([fp] { fp->bringToFront(); });
    frame->setOnClose(close_window);
    m_random_windows.push_back(std::move(frame));
}

void Player::saveLastFmCredentials(const std::string& username, const std::string& password)
{
    const std::string path = System::getStoragePath().to8Bit(true) + "/lastfm.conf";

    // Preserve everything except the entries being replaced; an empty new
    // password means "leave the stored password alone". A new password also
    // invalidates any persisted session_key (it belongs to the old login).
    std::string old_username;
    std::vector<std::string> kept;
    {
        std::ifstream in(System::pathFromUtf8(path));
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const bool is_user = line.rfind("username=", 0) == 0;
            const bool is_pass = line.rfind("password=", 0) == 0 ||
                                 line.rfind("password_hash=", 0) == 0;
            const bool is_session = line.rfind("session_key=", 0) == 0;
            if (is_user) {
                old_username = line.substr(std::string("username=").length());
                continue;
            }
            if ((is_pass || is_session) && !password.empty()) {
                continue;
            }
            if (is_session && username != old_username) {
                continue; // different account: the old session key is useless
            }
            if (!line.empty()) kept.push_back(line);
        }
    }

    System::createStoragePath();
#ifndef _WIN32
    // The file holds a plaintext password until the first successful
    // authentication swaps it for a session key: 0600.
    mode_t old_mask = umask(0077);
#endif
    std::ofstream out(System::pathFromUtf8(path), std::ios::trunc);
#ifndef _WIN32
    umask(old_mask);
#endif
    if (!out.is_open()) {
        Debug::log("player", "Failed to write Last.fm credentials to ", path);
        return;
    }
#ifndef _WIN32
    // umask only governs a file it creates. An existing lastfm.conf keeps its
    // old mode through std::ios::trunc -- a hand-made one is typically 0644 --
    // and a plaintext password is about to be written into it. Set the mode
    // before writing anything.
    std::error_code perm_ec;
    std::filesystem::permissions(System::pathFromUtf8(path),
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, perm_ec);
    if (perm_ec) {
        Debug::log("player", "Could not restrict ", path, " to 0600: ", perm_ec.message());
    }
#endif
    out << "username=" << username << "\n";
    if (!password.empty()) {
        out << "password=" << password << "\n";
    }
    for (const auto& line : kept) {
        out << line << "\n";
    }
}

std::vector<std::pair<std::string, std::string>> Player::mediaInfoRows()
{
    if (!stream) {
        // Stopped: every value is a placeholder.
        return {{"Container:", "---"}, {"Codec:", "---"}, {"Sampling Rate:", "---"},
                {"Bit Depth:", "---"}, {"Bitrate:", "---"}, {"Format:", "---"},
                {"Size on Disk:", "---"}};
    }

    const std::string codec = stream->getCodecName().to8Bit(true);
    const int bits = stream->getBitsPerSample();
    const unsigned int rate = stream->getRate();
    const unsigned int bitrate = stream->getBitrate();

    std::string codec_lc = codec;
    std::transform(codec_lc.begin(), codec_lc.end(), codec_lc.begin(), ::tolower);
    // Registry codec names are all-lowercase short ids ("flac", "mp3"):
    // uppercase those for display. A name that already carries uppercase is
    // the RTTI class-name fallback - show it verbatim, don't shout it.
    std::string codec_uc = codec;
    const bool registry_name = std::none_of(codec.begin(), codec.end(),
        [](unsigned char c) { return std::isupper(c); });
    if (registry_name) {
        std::transform(codec_uc.begin(), codec_uc.end(), codec_uc.begin(), ::toupper);
    }
    // Codecs whose accepted spelling is not simply the id in capitals.
    // Acronyms (MP3, FLAC, AAC, PCM, ALAC) do shout; proper names do not --
    // Xiph writes Vorbis, Opus and Speex, and the format is written xHE-AAC.
    static const std::map<std::string, std::string> kCodecDisplayNames = {
        {"vorbis",  "Vorbis"},
        {"opus",    "Opus"},
        {"speex",   "Speex"},
        {"xhe-aac", "xHE-AAC"},
        {"usac",    "xHE-AAC"},
        {"truehd",  "Dolby TrueHD"},
        {"mlp",     "MLP"},
        // Hyphenated, as ATSC and Dolby write them.
        {"ac3",     "AC-3"},
        {"eac3",    "E-AC-3"},
    };
    if (auto it = kCodecDisplayNames.find(codec_lc); it != kCodecDisplayNames.end()) {
        codec_uc = it->second;
    }

    // The container has a row of its own now. It used to be shown in place of
    // the codec for the formats whose "codec" is really a sample encoding --
    // Codec: WAVE for a .wav -- because there was nowhere else to put it; that
    // cost the codec its own row and said nothing about the container of
    // anything else.
    std::string codec_display = codec_uc;
    std::string container = "Unknown";
    if (auto* demuxed = dynamic_cast<DemuxedStream*>(stream)) {
        container = demuxed->getDemuxerType();
    }

    // A decoder that can name its profile wins: only the decoder knows an
    // AAC stream is HE-AACv2 rather than plain LC, because SBR and Parametric
    // Stereo are normally signalled implicitly in the bitstream rather than in
    // the container's header.
    const std::string codec_profile = stream->getCodecProfile().to8Bit(true);

    // Format descriptor, "PCM S32 LE" style. Uncompressed sources name their
    // wire format exactly; lossless coders show the sample format they carry;
    // lossy coders have no PCM sample format, so the codec stands alone.
    std::string format;
    if (codec_lc.find("pcm") != std::string::npos || codec_lc == "wav") {
        // Byte order belongs to the container, not the codec, so it has to be
        // asked for rather than assumed: AIFF stores samples most significant
        // byte first, as does Matroska's A_PCM/INT/BIG, while RIFF/WAV and
        // AIFF-C "sowt" store them least significant first. Saying LE for all
        // of them told an AIFF listener the opposite of the truth.
        bool big_endian = false;
        if (auto* pcm_stream = dynamic_cast<DemuxedStream*>(stream)) {
            big_endian = pcm_stream->getCurrentStreamInfo().big_endian_samples;
        }
        format = "PCM S" + std::to_string(bits > 0 ? bits : 16)
               + (big_endian ? " BE" : " LE");
    } else if (codec_lc.find("alaw") != std::string::npos || codec_lc.find("a-law") != std::string::npos) {
        format = "G.711 A-law";
    } else if (codec_lc.find("ulaw") != std::string::npos || codec_lc.find("mulaw") != std::string::npos ||
               codec_lc.find("mu-law") != std::string::npos) {
        format = "G.711 \xc2\xb5-law";
    } else if (codec_lc.find("g722") != std::string::npos) {
        format = "G.722";

    } else if (codec_lc == "ac3") {
        format = "Dolby Digital (AC-3)";
    } else if (codec_lc == "eac3") {
        format = "Dolby Digital Plus (E-AC-3)";
    } else if (codec_lc == "flac" || codec_lc == "alac" ||
               codec_lc == "truehd" || codec_lc == "mlp") {
        format = codec_uc + (bits > 0 ? " S" + std::to_string(bits) + " LE" : "");
    } else {
        format = codec_uc;
    }

    if (!codec_profile.empty()) {
        format = codec_profile;
    }

    // Size on disk (unknown for non-file sources)
    std::string size_str = "Unknown";
    {
        std::error_code ec;
        auto bytes = std::filesystem::file_size(
            System::pathFromUtf8(stream->getFilePath().to8Bit(true)), ec);
        if (!ec) {
            char buf[64];
            if (bytes >= 1024ull * 1024 * 1024) {
                snprintf(buf, sizeof(buf), "%.2f GiB", bytes / (1024.0 * 1024 * 1024));
            } else if (bytes >= 1024ull * 1024) {
                snprintf(buf, sizeof(buf), "%.2f MiB", bytes / (1024.0 * 1024));
            } else if (bytes >= 1024) {
                snprintf(buf, sizeof(buf), "%.1f KiB", bytes / 1024.0);
            } else {
                snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
            }
            size_str = std::string(buf) + " (" + std::to_string(bytes) + " bytes)";
        }
    }

    return {
        {"Container:", container},
        {"Codec:", codec_display},
        {"Sampling Rate:", rate > 0 ? std::to_string(rate) + " Hz" : "Unknown"},
        {"Bit Depth:", bits > 0 ? std::to_string(bits) + "-bit" : "Unknown"},
        {"Bitrate:", bitrate > 0 ? std::to_string((bitrate + 500) / 1000) + " kbps" : "Unknown"},
        {"Format:", format},
        {"Size on Disk:", size_str},
    };
}

void Player::refreshMediaInfoWindow()
{
    if (!m_mediainfo_window || m_mediainfo_values.empty()) {
        return;
    }
    const auto rows = mediaInfoRows();
    for (size_t i = 0; i < rows.size() && i < m_mediainfo_values.size(); ++i) {
        m_mediainfo_values[i]->setText(TagLib::String(rows[i].second, TagLib::String::UTF8));
    }
}

// Settings for the File -> "Media Information..." dialog: static rows built
// from the live stream at open time (Codec / Sampling Rate / Bit Depth /
// Bitrate / Format / Size on Disk), an OK button, nothing editable.
void Player::toggleMediaInfoWindow()
{
    if (m_mediainfo_window) {
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_mediainfo_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_mediainfo_window = nullptr;
        m_mediainfo_values.clear();
        return;
    }

    m_mediainfo_values.clear();
    const auto rows = mediaInfoRows();

    constexpr int kWidth = 320;
    const int rows_h = static_cast<int>(rows.size()) * 22;
    const int kHeight = 10 + rows_h + 10 + 24 + 10;

    auto client = std::make_unique<LayoutWidget>(kWidth, kHeight, false);
    client->setBackgroundColor(255, 255, 255);
    const SDL_Color black{0, 0, 0, 255};
    const SDL_Color white{255, 255, 255, 255};
    for (size_t i = 0; i < rows.size(); ++i) {
        const int y = 10 + static_cast<int>(i) * 22;
        client->addChild(std::make_unique<Label>(font.get(), Rect(12, y, 110, 16),
            TagLib::String(rows[i].first), black, white));
        auto value_label = std::make_unique<Label>(font.get(), Rect(126, y, kWidth - 138, 16),
            TagLib::String(rows[i].second, TagLib::String::UTF8), black, white);
        m_mediainfo_values.push_back(value_label.get());
        client->addChild(std::move(value_label));
    }

    auto close_window = [this] {
        if (!m_mediainfo_window) return;
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_mediainfo_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_mediainfo_window = nullptr;
        m_mediainfo_values.clear();
    };

    auto ok = std::make_unique<ButtonWidget>(80, 24);
    ok->setText(TagLib::String("OK"), font.get());
    ok->setPos(Rect(kWidth - 92, 10 + rows_h + 10, 80, 24));
    ok->setDefault(true);
    ok->setOnClick(close_window);
    client->addChild(std::move(ok));

    auto frame = std::make_unique<WindowFrameWidget>(kWidth, kHeight, "Media Information", font.get());
    frame->setResizable(false);
    frame->setMinimizable(false);
    frame->setMaximizable(false);
    frame->setClientArea(std::move(client));
    frame->refresh();
    Rect sz = frame->getPos();
    frame->setPos(Rect(80, 80, sz.width(), sz.height()));

    WindowFrameWidget* fp = frame.get();
    m_mediainfo_window = fp;
    frame->setOnDrag([fp](int dx, int dy) {
        Rect p = fp->getPos(); p.x(p.x() + dx); p.y(p.y() + dy); fp->setPos(p);
    });
    frame->setOnDragStart([fp] { fp->bringToFront(); });
    frame->setOnClose(close_window);
    m_random_windows.push_back(std::move(frame));
}

void Player::refreshAlbumArt()
{
    AlbumArtWidget* const window_art = m_albumart_window ? m_albumart_widget : nullptr;
    AlbumArtWidget* const visualizer_art = albumArtModeShown() ? m_visualizer_art : nullptr;

    if (window_art || visualizer_art) {
        const std::optional<PsyMP3::Tag::Picture> cover =
            stream ? stream->getCoverArt() : std::nullopt;
        for (AlbumArtWidget* art : {window_art, visualizer_art}) {
            if (!art) {
                continue;
            }
            if (cover && !cover->isEmpty()) {
                art->setImage(cover->data.data(), cover->data.size());
            } else {
                art->clearImage();
            }
        }
    } else if (m_visualizer_art) {
        m_visualizer_art->clearImage(); // mode off: don't hold a cover nobody sees
    }

    // Album Art Mode puts the cover where the spectrum is drawn. A track with
    // no cover gets the canvas's own message, white on black, not the
    // spectrum back.
    const bool show_art = visualizer_art != nullptr;
    if (m_visualizer_art) {
        m_visualizer_art->setVisible(show_art);
    }
    if (m_spectrum_widget) {
        m_spectrum_widget->setVisible(!show_art);
    }
}

void Player::toggleAlbumArtMode()
{
    if (m_power_saver) {
        // Power Saver holds the cover up; the A key says why it stays.
        showToast("Album Art Mode: On (Power Saver)");
        return;
    }
    m_album_art_mode = !m_album_art_mode;
    saveSettings();
    refreshAlbumArt();
    applySpectrumFeed(); // no spectrum is computed behind the cover
    showToast(m_album_art_mode ? "Album Art Mode: On" : "Album Art Mode: Off");
}

void Player::toggleShowLyrics()
{
    m_show_lyrics = !m_show_lyrics;
    saveSettings();
    if (m_lyrics_widget) {
        m_lyrics_widget->setVisible(m_show_lyrics);
    }
    showToast(m_show_lyrics ? "Show Lyrics: On" : "Show Lyrics: Off");
}

// Playback -> "View Album Art...": the playing track's embedded cover in a
// fixed 300x300 client area, following the track as it changes.
void Player::toggleAlbumArtWindow()
{
    auto close_window = [this] {
        if (!m_albumart_window) return;
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_albumart_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_albumart_window = nullptr;
        m_albumart_widget = nullptr;
        showToast("Album Art: Closed");
    };

    if (m_albumart_window) {
        close_window();
        return;
    }

    constexpr int kSize = 300;

    auto client = std::make_unique<LayoutWidget>(kSize, kSize, false);
    client->setBackgroundColor(255, 255, 255);
    auto art = std::make_unique<AlbumArtWidget>(kSize, kSize, font.get());
    art->setPos(Rect(0, 0, kSize, kSize));
    m_albumart_widget = art.get();
    client->addChild(std::move(art));

    auto frame = std::make_unique<WindowFrameWidget>(kSize, kSize, "Album Art", font.get());
    frame->setResizable(false);
    frame->setMinimizable(false);
    frame->setMaximizable(false);
    frame->setClientArea(std::move(client));
    frame->refresh();
    Rect sz = frame->getPos();
    frame->setPos(Rect(120, 50, sz.width(), sz.height()));

    WindowFrameWidget* fp = frame.get();
    m_albumart_window = fp;
    frame->setOnDrag([fp](int dx, int dy) {
        Rect p = fp->getPos(); p.x(p.x() + dx); p.y(p.y() + dy); fp->setPos(p);
    });
    frame->setOnDragStart([fp] { fp->bringToFront(); });
    frame->setOnClose(close_window);
    m_random_windows.push_back(std::move(frame));

    refreshAlbumArt();
    showToast("Album Art: Opened");
}

void Player::toggleEqualizerWindow()
{
    if (m_eq_window) {
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_eq_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_eq_window = nullptr;
        m_eq_client = nullptr;
        showToast("Equalizer: Closed");
        return;
    }

    std::vector<std::string> labels;
    std::vector<double> gains;
    for (int i = 0; i < Equalizer::kNumBands; ++i) {
        labels.emplace_back(Equalizer::bandLabel(i));
        gains.push_back(m_eq_gains[i]);
    }

    auto client = std::make_unique<EqualizerWindow>(
        font.get(), labels, Equalizer::kMinGainDb, Equalizer::kMaxGainDb, gains, m_eq_enabled,
        getVolume());
    m_eq_client = client.get();
    client->setOnVolumeChanged([this](double v) { setVolume(v); });
    client->setOnBandChanged([this](int band, double db) {
        if (band >= 0 && band < static_cast<int>(m_eq_gains.size()))
            m_eq_gains[band] = static_cast<float>(db);
        if (audio) audio->setEqBandGain(band, static_cast<float>(db));
    });
    client->setOnEnabledChanged([this](bool on) {
        m_eq_enabled = on;
        if (audio) audio->setEqEnabled(on);
    });
    client->setOnStatus([this](const std::string& msg) { showToast(msg); });

    const int cw = client->getPos().width();
    const int ch = client->getPos().height();
    auto frame = std::make_unique<WindowFrameWidget>(cw, ch, "Equalizer", font.get());
    frame->setResizable(false); // fixed-size window
    frame->setMinimizable(false);
    frame->setMaximizable(false);
    frame->setClientArea(std::move(client));
    frame->refresh();
    Rect sz = frame->getPos();
    frame->setPos(Rect(40, 40, sz.width(), sz.height()));

    WindowFrameWidget* fp = frame.get();
    m_eq_window = fp;
    frame->setOnDrag([fp](int dx, int dy) {
        Rect p = fp->getPos(); p.x(p.x() + dx); p.y(p.y() + dy); fp->setPos(p);
    });
    frame->setOnDragStart([fp] { fp->bringToFront(); });
    frame->setOnClose([this, fp] {
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [fp](const auto& w) { return w.get() == fp; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_eq_window = nullptr;
        m_eq_client = nullptr;
        showToast("Equalizer: Closed");
    });
    m_random_windows.push_back(std::move(frame));
    showToast("Equalizer: Opened");
}

/**
 * @brief Shows the "About PsyMP3" dialog (Help > About, or F1).
 *
 * Opens a single About window with the shared version/copyright text. If it is
 * already open, brings it to the front instead of opening a second copy.
 */
void Player::showAboutWindow()
{
    // Toggle: close if already open (matching Equalizer / Playlist Manager).
    if (m_about_window) {
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [this](const auto& w) { return w.get() == m_about_window; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_about_window = nullptr;
        return;
    }

    auto client = std::make_unique<AboutWindow>(font.get());
    AboutWindow* about = client.get();

    // Default to a 500x290 window, clamped so the whole window (client + frame
    // borders) fits the desktop. Resizable frame overhead: 8px wide, 27px tall
    // (titlebar + borders). Oversized content then scrolls.
    constexpr int kFrameBorderH = 8;
    constexpr int kFrameBorderV = 27;
    constexpr int kScreenMargin = 8;
    constexpr int kDefaultWindowW = 500;
    constexpr int kDefaultWindowH = 290;
    const int max_client_w = Display::LOGICAL_WIDTH  - kFrameBorderH - kScreenMargin * 2;
    const int max_client_h = Display::LOGICAL_HEIGHT - kFrameBorderV - kScreenMargin * 2;
    const int cw = std::min(kDefaultWindowW - kFrameBorderH, max_client_w);
    const int ch = std::min(kDefaultWindowH - kFrameBorderV, max_client_h);

    auto frame = std::make_unique<WindowFrameWidget>(cw, ch, "About PsyMP3", font.get());
    frame->setResizable(true);
    frame->setMinimizable(false);
    frame->setMaximizable(true);
    frame->setClientArea(std::move(client));
    frame->refresh();
    // refresh() blanked the client surface and setClientArea sized it; re-flow
    // the AboutWindow to the (possibly clamped) client size and repaint.
    about->onClientResized(cw, ch);

    // Center horizontally, a bit below center, and clamp the FULL window frame
    // fully on-screen.
    Rect sz = frame->getPos();
    int x = (Display::LOGICAL_WIDTH - sz.width()) / 2;
    int y = (Display::LOGICAL_HEIGHT - sz.height()) / 2 + 48;
    x = std::max(0, std::min(x, Display::LOGICAL_WIDTH - sz.width()));
    y = std::max(0, std::min(y, Display::LOGICAL_HEIGHT - sz.height()));
    frame->setPos(Rect(x, y, sz.width(), sz.height()));

    WindowFrameWidget* fp = frame.get();
    m_about_window = fp;
    frame->setOnDrag([fp](int dx, int dy) {
        Rect p = fp->getPos(); p.x(p.x() + dx); p.y(p.y() + dy); fp->setPos(p);
    });
    frame->setOnDragStart([fp] { fp->bringToFront(); });
    // Re-flow the text and re-layout the button/scrollbar when the user resizes.
    frame->setOnResize([about](int w, int h) { about->onClientResized(w, h); });

    // Shared dismiss path for both the frame's close button and the Ok button.
    // deferWidgetDeletion makes it safe to call from within the button's click.
    auto dismiss = [this, fp] {
        auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                               [fp](const auto& w) { return w.get() == fp; });
        if (it != m_random_windows.end()) {
            deferWidgetDeletion(std::move(*it));
            m_random_windows.erase(it);
        }
        m_about_window = nullptr;
    };
    frame->setOnClose(dismiss);
    about->setOnOk(dismiss);

    fp->bringToFront();
    m_random_windows.push_back(std::move(frame));
}

void Player::showUrlDialog(const std::string& title, std::function<void(const std::string&)> on_ok)
{
    closeUrlDialog();

    auto client = std::make_unique<UrlDialogClient>(font.get());
    UrlDialogClient* dialog = client.get();

    auto frame = std::make_unique<WindowFrameWidget>(UrlDialogClient::WIDTH, UrlDialogClient::HEIGHT,
                                                     title, font.get());
    frame->setResizable(false);
    frame->setMinimizable(false);
    frame->setMaximizable(false);
    frame->setClientArea(std::move(client));
    frame->refresh();

    // Centered, and clamped fully on-screen.
    Rect sz = frame->getPos();
    int x = (Display::LOGICAL_WIDTH - sz.width()) / 2;
    int y = (Display::LOGICAL_HEIGHT - sz.height()) / 2;
    x = std::max(0, std::min(x, Display::LOGICAL_WIDTH - sz.width()));
    y = std::max(0, std::min(y, Display::LOGICAL_HEIGHT - sz.height()));
    frame->setPos(Rect(x, y, sz.width(), sz.height()));

    WindowFrameWidget* fp = frame.get();
    m_url_dialog = fp;
    frame->setOnDrag([fp](int dx, int dy) {
        Rect p = fp->getPos(); p.x(p.x() + dx); p.y(p.y() + dy); fp->setPos(p);
    });
    frame->setOnDragStart([fp] { fp->bringToFront(); });
    frame->setOnClose([this] { closeUrlDialog(); });
    dialog->setOnCancel([this] { closeUrlDialog(); });
    dialog->setOnOk([this, on_ok = std::move(on_ok)](const std::string& text) {
        // Pasted URLs often bring a trailing newline or spaces with them.
        const size_t first = text.find_first_not_of(" \t\r\n");
        const size_t last = text.find_last_not_of(" \t\r\n");
        const std::string url = (first == std::string::npos) ? std::string()
                                                             : text.substr(first, last - first + 1);
        if (url.find("://") == std::string::npos) {
            showToast(url.empty() ? "Enter a URL" : "Not a URL: " + url);
            return;
        }
        // on_ok lives in this lambda, which closing the dialog will destroy
        // (deferred, but don't rely on it).
        auto callback = on_ok;
        closeUrlDialog();
        callback(url);
    });

    fp->bringToFront();
    m_random_windows.push_back(std::move(frame));
    focusWidget(dialog->input());
}

void Player::closeUrlDialog()
{
    if (!m_url_dialog) {
        return;
    }
    auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                           [this](const auto& w) { return w.get() == m_url_dialog; });
    if (it != m_random_windows.end()) {
        deferWidgetDeletion(std::move(*it));
        m_random_windows.erase(it);
    }
    m_url_dialog = nullptr;
}

/**
 * @brief Toggles the test window B (160x60 window).
 *
 * Deliberately unwired: the B key handler was removed in handleKeyPress. This
 * is retained (not dead code) so the debug window can be re-enabled quickly.
 */
void Player::toggleTestWindowB()
{
    if (m_test_window_b) {
        // Close the window
        m_test_window_b.reset();
        showToast("Test Window B: Closed");
    } else {
        // Open the window (client area is 160x60)
        m_test_window_b = std::make_unique<WindowFrameWidget>(160, 60, "Test Window B", font.get());
        m_test_window_b->setResizable(false); // Make window B non-resizable (triggers refresh)
        
        // Only set position, keep the calculated size from setResizable(false)
        Rect calculated_size = m_test_window_b->getPos();
        m_test_window_b->setPos(Rect(200, 200, calculated_size.width(), calculated_size.height()));
        
        // Set up drag callbacks
        m_test_window_b->setOnDrag([this](int dx, int dy) {
            Rect current_pos = m_test_window_b->getPos();
            current_pos.x(current_pos.x() + dx);
            current_pos.y(current_pos.y() + dy);
            m_test_window_b->setPos(current_pos);
        });
        
        m_test_window_b->setOnDragStart([this]() {
            m_test_window_b->bringToFront();
        });
        
        // Set up window control callbacks
        m_test_window_b->setOnClose([this]() {
            showToast("Test Window B: Closed");
            this->deferDelete(m_test_window_b);
        });
        
        m_test_window_b->setOnMinimize([this]() {
            showToast("Test Window B: Minimized");
        });
        
        m_test_window_b->setOnMaximize([this]() {
            showToast("Test Window B: Maximized");
        });
        
        m_test_window_b->setOnControlMenu([this]() {
            showToast("Test Window B: Control Menu");
        });
        
        m_test_window_b->setOnResize([this](int new_width, int new_height) {
            showToast("Test Window B: Resized to " + std::to_string(new_width) + "x" + std::to_string(new_height));
        });
        
        showToast("Test Window B: Opened");
    }
}

/**
 * @brief Creates five randomly-placed, randomly-sized `WindowFrameWidget` test windows.
 *
 * The J key that spawned a batch of five windows with randomised positions and
 * sizes is deliberately disabled (its handler was removed in handleKeyPress).
 * This method is retained (not dead code) so the feature can be re-enabled
 * quickly. Each window has close and drag callbacks set up to maintain the
 * `m_random_windows` vector.
 */
void Player::createRandomWindows()
{
    // Create distributions for random window properties
    std::uniform_int_distribution<int> width_dist(100, 299);
    std::uniform_int_distribution<int> height_dist(80, 229);
    std::uniform_int_distribution<int> x_dist(0, 399);
    std::uniform_int_distribution<int> y_dist(0, 299);

    // Create 5 random windows each time J is pressed
    for (int i = 0; i < 5; i++) {
        // Generate random window properties for client area
        int client_width = width_dist(m_rng);     // 100-299px wide client area
        int client_height = height_dist(m_rng);   // 80-229px tall client area
        int x = x_dist(m_rng);                    // Random X position (0-399)
        int y = y_dist(m_rng);                    // Random Y position (0-299)
        
        // Create WindowFrameWidget directly like H and B windows
        std::string title = "Random Window " + std::to_string(++m_random_window_counter);
        auto window = std::make_unique<WindowFrameWidget>(client_width, client_height, title, font.get());
        window->setPos(Rect(x, y, client_width + 8, client_height + 27)); // Include frame borders
        
        // Set up callbacks using the WindowFrameWidget system like H/B windows
        window->setOnClose([this, window_ptr = window.get()]() {
            // Remove from our vector and decrement counter
            auto it = std::find_if(m_random_windows.begin(), m_random_windows.end(),
                                  [window_ptr](const auto& w) { return w.get() == window_ptr; });
            if (it != m_random_windows.end()) {
                // Defer destruction rather than erase in place: this lambda is
                // the window's own m_on_close, so destroying the widget here
                // would run ~WindowFrameWidget while its handler is executing.
                // The H and B test windows defer for the same reason.
                deferWidgetDeletion(std::move(*it));
                m_random_windows.erase(it);
            }
            m_random_window_counter--;
            showToast("Random window closed (Total: " + std::to_string(m_random_window_counter) + ")");
        });
        
        window->setOnDrag([window_ptr = window.get()](int dx, int dy) {
            Rect current_pos = window_ptr->getPos();
            current_pos.x(current_pos.x() + dx);
            current_pos.y(current_pos.y() + dy);
            window_ptr->setPos(current_pos);
        });
        
        window->setOnDragStart([window_ptr = window.get()]() {
            window_ptr->bringToFront();
        });
        
        // Add to our random windows vector (managed by Player like H/B windows)
        m_random_windows.push_back(std::move(window));
    }
    
    showToast("Created 5 random windows (Total: " + std::to_string(m_random_window_counter) + ")");
}

/**
 * @brief Checks whether the Last.fm scrobble threshold has been reached for the current track.
 *
 * Scrobbles when the track has been playing for at least the lesser of
 * 50 % of its duration or 4 minutes, and only for tracks longer than 30 s.
 * Called inside the GUI-update loop approximately every 30 s.
 */
void Player::checkScrobbling()
{
    if (!stream || !m_lastfm || m_track_scrobbled || m_track_start_time == 0) {
        return;
    }

    /*
     * Internet radio: a title is normally scrobbled when the next one
     * arrives. One that has already played long enough without being heard
     * to its end -- half its announced length, else four minutes, Last.fm's
     * ceiling -- is scrobbled now, which also covers the first title, joined
     * mid-song, and a title the station never follows.
     */
    if (stream->isLive()) {
        scrobbleFinishedLiveTitle(false);
        return;
    }

    Uint32 current_time = SDL_GetTicks();
    Uint32 elapsed_ms = current_time - m_track_start_time;
    
    // Scrobble criteria: track played >50% OR >4 minutes (240000ms)
    unsigned long track_length_ms = stream->getLength();
    unsigned long required_time = std::min(track_length_ms / 2, 240000UL);
    
    if (elapsed_ms >= required_time && track_length_ms > 30000) { // Only scrobble tracks >30 seconds
        // Create track object from stream data for scrobbling
        // Use a dummy path since we're creating this for metadata only
        track scrobble_track(TagLib::String(""), stream->getArtist(), stream->getTitle());
        scrobble_track.SetLen(static_cast<unsigned int>(track_length_ms / 1000)); // Convert to seconds
        scrobble_track.setAlbum(stream->getAlbum());
        // Same policy as now-playing: first credited artist + MBID to
        // Last.fm, full joined credit on screen.
        scrobble_track.setScrobbleArtist(stream->getPrimaryArtist());
        scrobble_track.setMusicBrainzID(stream->getMusicBrainzID());

        if (m_lastfm->scrobbleTrack(scrobble_track)) {
            m_track_scrobbled = true;
            std::cout << "Player: Scrobbled track: " << stream->getArtist() << " - " << stream->getTitle() << std::endl;
        }
    }
}

/**
 * @brief Write the playing stream's metadata into its playlist row. A file's
 *        tags replace whatever the row had (a stale EXTINF, say); an internet
 *        radio row is named for the station, which stays while its songs
 *        change, and keeps what it had if the station gives no name.
 */
void Player::updatePlaylistRowFromStream()
{
    if (!playlist || !stream) {
        return;
    }
    if (stream->isLive()) {
        /*
         * setStationNameAt(), not the merging update: an artist the row came
         * with ("#EXTINF:-1,BBC - Radio 1") must not stay beside the name.
         */
        playlist->setStationNameAt(playlist->getPosition(), stream->getFilePath(), stream->getStationName());
        return;
    }
    playlist->updateTrackMetadataAt(playlist->getPosition(), stream->getFilePath(),
                                    stream->getArtist(), stream->getTitle(),
                                    stream->getAlbum(), stream->getLength() / 1000);
}

/**
 * @brief Start the scrobble clock for a stream that has just begun playing.
 *        A live stream's titles are tracks of their own: the one playing now
 *        (if it has said yet) was joined mid-song, and later ones are noticed
 *        by updateState().
 */
void Player::startScrobblingForStream()
{
    if (stream && stream->isLive()) {
        m_seen_meta_generation = stream->getMetadataGeneration();
        m_stream_title_changed = false;
        /*
         * Waiting for the first title -- the one joined mid-song -- only when
         * nothing is known yet: a chained Ogg station's tags name the song
         * playing at the join, and the title after it is heard whole.
         */
        const TagLib::String opening_title = stream->getTitle();
        m_live_awaiting_first_title = m_seen_meta_generation == 0 && stream->getArtist().isEmpty() &&
                                      (opening_title.isEmpty() || opening_title == stream->getStationName());
        beginLiveTitle(true);
        submitNowPlaying();
        return;
    }
    startTrackScrobbling();
}

/**
 * @brief Take the live stream's current artist and title as the track now
 *        playing, and restart the scrobble clock for it.
 * @param first Whether it is the first title since the stream opened.
 */
void Player::beginLiveTitle(bool first)
{
    if (!stream) {
        return;
    }
    m_live_scrobble_artist = stream->getArtist();
    m_live_scrobble_title = stream->getTitle();
    m_live_scrobble_album = TagLib::String();  // a station is not an album
    m_live_title_is_music = stream->isCurrentTitleMusic();
    m_live_title_started_at = time(nullptr);
    m_live_title_start_samples = audio ? audio->getSamplesPlayed() : 0;
    m_live_title_length_ms = stream->getCurrentTitleLengthMs();
    m_live_first_title = first;
    m_track_start_time = SDL_GetTicks();
    m_track_scrobbled = false;
}

/**
 * @brief Time the current live title has been heard: samples played since it
 *        began, so time paused does not count.
 * @return Milliseconds.
 */
uint64_t Player::liveTitlePlayedMs() const
{
    if (!audio || audio->getRate() <= 0) return 0;
    const uint64_t played = audio->getSamplesPlayed();
    if (played < m_live_title_start_samples) return 0; // the device restarted its count
    return (played - m_live_title_start_samples) * 1000 / static_cast<uint64_t>(audio->getRate());
}

/**
 * @brief How long the live title must play to be scrobbled.
 * @param heard_to_end Whether it has ended rather than been cut off.
 * @return Milliseconds, or UINT64_MAX for never.
 */
uint64_t Player::liveScrobbleThresholdMs(bool heard_to_end) const
{
    constexpr uint64_t kFourMinutes = 240000;
    if (m_live_title_length_ms > 0) {
        // Last.fm: tracks of 30 s or less are not scrobbled at all.
        if (m_live_title_length_ms <= 30000) return UINT64_MAX;
        return std::min(m_live_title_length_ms / 2, kFourMinutes);
    }
    /*
     * No length: a title heard from its start to its end was heard whole,
     * whatever it lasted; one joined mid-song, or cut off, must have played
     * Last.fm's ceiling.
     */
    return heard_to_end && !m_live_first_title ? 30000 : kFourMinutes;
}

/**
 * @brief Scrobble the live title, if it qualifies: music, an artist and a
 *        title, and played long enough (liveScrobbleThresholdMs()). Stamped
 *        with its start time; its length is the station's when it gave one.
 * @param heard_to_end Whether the next title has begun.
 */
void Player::scrobbleFinishedLiveTitle(bool heard_to_end)
{
    if (!m_lastfm || m_track_scrobbled || m_track_start_time == 0 || !m_live_title_is_music ||
        m_live_scrobble_artist.isEmpty() || m_live_scrobble_title.isEmpty()) {
        return;
    }
    const uint64_t played_ms = liveTitlePlayedMs();
    if (played_ms < liveScrobbleThresholdMs(heard_to_end)) {
        return;
    }
    /*
     * A title the station announces again after a spot or a blank one is the
     * same song resumed, not a new play: scrobbled once.
     */
    const TagLib::String key = m_live_scrobble_artist + "\n" + m_live_scrobble_title;
    if (key == m_last_live_scrobble && time(nullptr) - m_last_live_scrobble_at < 600) {
        m_track_scrobbled = true;
        return;
    }
    track scrobble_track(TagLib::String(""), m_live_scrobble_artist, m_live_scrobble_title);
    scrobble_track.SetLen(static_cast<unsigned int>((m_live_title_length_ms > 0 ? m_live_title_length_ms : played_ms) / 1000));
    scrobble_track.setAlbum(m_live_scrobble_album);
    scrobble_track.setScrobbleArtist(m_live_scrobble_artist);
    if (m_lastfm->scrobbleTrack(scrobble_track, m_live_title_started_at)) {
        m_track_scrobbled = true;
        m_last_live_scrobble = key;
        m_last_live_scrobble_at = time(nullptr);
        Debug::log("lastfm", "Player: scrobbled stream title ", m_live_scrobble_artist.to8Bit(true),
                   " - ", m_live_scrobble_title.to8Bit(true));
    }
}

/**
 * @brief Leaving a live stream: its current title is scrobbled if it has
 *        played long enough, as it would be when the next title came.
 */
void Player::scrobbleLiveTitleOnLeaving()
{
    if (!stream || !stream->isLive() || m_track_scrobbled) {
        return;
    }
    const uint64_t needed = liveScrobbleThresholdMs(false);
    const uint64_t played = liveTitlePlayedMs();
    if ((played < needed || !m_live_title_is_music) && !m_live_scrobble_title.isEmpty()) {
        Debug::log("lastfm", "Player: leaving the stream; not scrobbling ", m_live_scrobble_artist.to8Bit(true),
                   " - ", m_live_scrobble_title.to8Bit(true), " (played ", std::to_string(played / 1000),
                   " s of ", needed == UINT64_MAX ? std::string("-") : std::to_string(needed / 1000),
                   " s needed", m_live_title_is_music ? "" : ", not music", ")");
        return;
    }
    scrobbleFinishedLiveTitle(false);
}

/**
 * @brief Show a live stream's new picture where pictures are shown.
 */
void Player::onStreamArtworkChanged()
{
    if (!stream || !stream->isLive()) {
        return;
    }
    refreshAlbumArt();
#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updateMetadata(
            stream->getArtist().to8Bit(true),
            stream->getTitle().to8Bit(true),
            stream->getAlbum().to8Bit(true),
            static_cast<uint64_t>(stream->getLength()) * 1000,
            mprisArtUrl(stream)
        );
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    publishMacNowPlaying();
#endif
}

/**
 * @brief Handle a new title on a live stream: scrobble the old one, then
 *        show the new one everywhere a track is shown.
 */
void Player::onStreamTitleChanged()
{
    if (!stream || !stream->isLive()) {
        return;
    }
    scrobbleFinishedLiveTitle();
    const bool first = m_live_awaiting_first_title;
    m_live_awaiting_first_title = false;
    beginLiveTitle(first);
    Debug::log("player", "Player: stream now playing ", stream->getArtist().to8Bit(true), " - ",
               stream->getTitle().to8Bit(true));

    // A station that gave no name may have just said it in a spot.
    updatePlaylistRowFromStream();
    updateInfo();
    submitNowPlaying(); // Last.fm now-playing and Discord
#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updateMetadata(
            stream->getArtist().to8Bit(true),
            stream->getTitle().to8Bit(true),
            stream->getAlbum().to8Bit(true),
            static_cast<uint64_t>(stream->getLength()) * 1000,
            mprisArtUrl(stream)
        );
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    publishMacNowPlaying();
#endif
#ifdef _WIN32
    if (system) system->announceNowPlaying(stream->getArtist(), stream->getTitle(), stream->getAlbum());
#endif
}

/**
 * @brief Starts scrobbling tracking for the current track.
 *
 * Records the start time and clears the `m_track_scrobbled` flag, then
 * calls `submitNowPlaying()` to update the Last.fm "Now Playing" status.
 */
void Player::startTrackScrobbling()
{
    m_track_start_time = SDL_GetTicks();
    m_track_scrobbled = false;
    
    // Submit "Now Playing" status
    submitNowPlaying();
}

/**
 * @brief Submits the currently playing track as the Last.fm "Now Playing" status.
 *
 * Does nothing if there is no active stream or Last.fm manager.
 */
void Player::submitNowPlaying()
{
    if (!stream) {
        return;
    }

    if (m_lastfm && stream->isLive()) {
        // Internet radio: only songs with an artist, not the station's own
        // spots; the station's name is not an album, and the announced
        // artist is the one to credit (the stream has no tags to take a
        // primary artist from).
        if (stream->isCurrentTitleMusic() && !stream->getArtist().isEmpty() &&
            !stream->getTitle().isEmpty()) {
            track now_playing_track(TagLib::String(""), stream->getArtist(), stream->getTitle());
            now_playing_track.setScrobbleArtist(stream->getArtist());
            m_lastfm->setNowPlaying(now_playing_track);
        } else {
            // A spot, or a title without an artist: the last song is not playing any more.
            m_lastfm->unsetNowPlaying();
        }
    } else if (m_lastfm) {
        // Create track object from stream data
        // Use a dummy path since we're creating this for metadata only
        track now_playing_track(TagLib::String(""), stream->getArtist(), stream->getTitle());
        now_playing_track.SetLen(static_cast<unsigned int>(stream->getLength() / 1000)); // Convert to seconds
        now_playing_track.setAlbum(stream->getAlbum());
        // Last.fm gets the first credited artist and the MusicBrainz ID; the
        // full joined credit stays on screen.
        now_playing_track.setScrobbleArtist(stream->getPrimaryArtist());
        now_playing_track.setMusicBrainzID(stream->getMusicBrainzID());

        m_lastfm->setNowPlaying(now_playing_track);
    }

    // Discord mirrors playback state and has nothing to do with scrobbling.
    // Sharing the early return meant no presence update whenever m_lastfm was
    // absent -- including the window where saving credentials resets it.
    updateDiscordPresence();
}

/**
 * @brief Mirrors the player state onto Discord Rich Presence.
 *
 * Playing: track/artist/album with a progress bar anchored at the current
 * position (and Cover Art Archive artwork when the file carries a MusicBrainz
 * release ID). Paused: same card without the bar. Stopped: presence cleared.
 */
void Player::updateDiscordPresence()
{
    if (!m_discord) {
        return;
    }
    if (stream && state == PlayerState::Playing) {
        unsigned long pos_ms = 0;
        if (audio && audio->getRate() > 0) {
            pos_ms = (audio->getSamplesPlayed() * 1000) / audio->getRate();
        }
        // Fully untagged file: show the filename stem, matching the UI's own
        // fallback, instead of a blank/"Unknown Track" card. Local files only
        // -- a remote URL's last path segment can carry a session token or an
        // otherwise private path, and this text is published to a third party.
        // DiscordPresence substitutes "Unknown Track" for an empty title.
        std::string title = stream->getTitle().to8Bit(true);
        if (title.empty()) {
            std::string path = stream->getFilePath().to8Bit(true);
            const bool remote = path.compare(0, 7, "http://") == 0 ||
                                path.compare(0, 8, "https://") == 0;
            if (!remote) {
                size_t slash = path.find_last_of("/\\");
                if (slash != std::string::npos) path.erase(0, slash + 1);
                size_t dot = path.find_last_of('.');
                if (dot != std::string::npos && dot > 0) path.erase(dot);
                title = path;
            }
        }
        /*
         * A station's name stands in for the album on screen, but it is no
         * album: Discord would search MusicBrainz for a release of that name
         * by each song's artist, and show it as the album too.
         */
        m_discord->setNowPlaying(stream->getArtist().to8Bit(true),
                                 title,
                                 stream->isLive() ? std::string() : stream->getAlbum().to8Bit(true),
                                 stream->getLength() / 1000,
                                 static_cast<unsigned int>(pos_ms / 1000),
                                 stream->getMusicBrainzReleaseID().to8Bit(true),
                                 stream->getPrimaryArtist().to8Bit(true));
    } else if (stream && state == PlayerState::Paused) {
        m_discord->setPaused();
    } else {
        m_discord->clear();
    }
}

void Player::toggleDiscordPresence()
{
    m_discord_presence = !m_discord_presence;
    if (m_discord) {
        m_discord->setEnabled(m_discord_presence);
        if (m_discord_presence) {
            updateDiscordPresence(); // show the current track right away
        }
    }
    saveSettings();
    showToast(m_discord_presence ? "Discord Presence: On" : "Discord Presence: Off");
}

/**
 * @brief Sets the player volume (0.0 = mute, 1.0 = full).
 *
 * Clamps the value to [0.0, 1.0], forwards it to the `Audio` object if
 * active, shows a volume-level toast, and notifies MPRIS.
 *
 * @param volume Desired volume level.
 */
void Player::setVolume(double volume) {
    if (volume < 0.0) volume = 0.0;
    if (volume > 1.0) volume = 1.0;
    m_volume = static_cast<float>(volume);

    if (audio) {
        audio->setVolume(m_volume);
    }

    // Show toast with new volume percentage
    int percentage = static_cast<int>(m_volume * 100 + 0.5f); // Round to nearest integer
    showToast("Volume: " + std::to_string(percentage) + "%");

    // Reflect the change on the equalizer window's volume slider (no echo:
    // setVolume() there suppresses its onVolumeChanged callback).
    if (m_eq_client) {
        m_eq_client->setVolume(static_cast<double>(m_volume));
    }

#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updateVolume(static_cast<double>(m_volume));
    }
#endif
}

/**
 * @brief Returns the current player volume.
 * @return Volume level in [0.0, 1.0].
 */
double Player::getVolume() const {
    return static_cast<double>(m_volume);
}

/**
 * @brief Enables or disables shuffle mode and shows a confirmation toast.
 *
 * Delegates to `Playlist::setShuffle()` and notifies MPRIS.
 *
 * @param shuffle `true` to enable shuffle, `false` to disable.
 */
void Player::setShuffle(bool shuffle) {
    if (playlist) {
        playlist->setShuffle(shuffle);
    }

    std::string msg = shuffle ? "Shuffle: On" : "Shuffle: Off";
    showToast(msg);

#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updateShuffle(shuffle);
    }
#endif
}

/**
 * @brief Returns whether shuffle mode is currently active.
 * @return `true` if shuffle is on.
 */
bool Player::getShuffle() const {
    if (playlist) {
        return playlist->isShuffle();
    }
    return false;
}

void Player::setAvoidDupes(bool avoid) {
    if (playlist) {
        playlist->setAvoidDupes(avoid);
    }
    m_pending_avoid_dupes = avoid;
    saveSettings(); // persist the setting itself immediately
    showToast(avoid ? "Avoid Dupes: On" : "Avoid Dupes: Off");
}

bool Player::getAvoidDupes() const {
    if (playlist) {
        return playlist->isAvoidDupes();
    }
    return m_pending_avoid_dupes;
}

/**
 * @brief Clears the list of deferred-deletion widgets.
 *
 * Called at the end of each event loop iteration to safely destroy widgets
 * whose lifetime must outlast the event that triggered their removal.
 */
void Player::processDeferredDeletions() {
    m_deferred_widgets.clear();
}

/**
 * @brief Moves a widget into the deferred-deletion queue.
 *
 * The widget's destructor is deferred until `processDeferredDeletions()` is
 * called at the end of the current event-loop iteration.
 *
 * @param widget Widget to defer-delete; must be non-null.
 */
void Player::deferWidgetDeletion(std::unique_ptr<Widget> widget) {
    if (widget) {
        m_deferred_widgets.push_back(std::move(widget));
    }
}

void Player::handleStartFirstTrackEvent() {
    if (playlist->entries() > 0) {
        // Use findFirstPlayableTrack to locate the first playable track
        if (!findFirstPlayableTrack()) {
            // No playable tracks found
            stop();
            updateInfo(false, "No playable tracks found in playlist.");
        }
    }
}

void Player::handleDoNextTrackEvent() {
    nextTrack(m_num_tracks_in_current_stream > 0 ? m_num_tracks_in_current_stream : 1);
}

void Player::handleDoPrevTrackEvent() {
    prevTrack();
}

void Player::handleTrackLoadSuccessEvent(TrackLoadResult* result) {
    Debug::log("loader", "Player::handleUserEvent(TRACK_LOAD_SUCCESS) called.");
    m_skip_attempts = 0; // Reset skip counter on a successful load.
    Stream* new_stream = result->stream;
    m_num_tracks_in_current_stream = result->num_chained_tracks;
    std::vector<AudioSample> primed_samples = std::move(result->primed_samples);
    const bool primed_eof = result->primed_eof;
    delete result; // Free the result struct

    m_loading_track = false; // Loading complete

    // If a stop/clear-playlist happened while this load was in flight, this
    // result is for a track no longer meant to play — discard it instead of
    // resurrecting playback on an empty/stopped player.
    if (m_cancel_inflight_load) {
        Debug::log("loader", "Discarding load result cancelled by stop/clearPlaylist.");
        delete new_stream;
        m_cancel_inflight_load = false;
        m_pending_load_active = false;
        return;
    }
    // If a newer navigation superseded this request while it was loading, this
    // stream is for an outdated cursor position. Discard it (so it can't play
    // the wrong track or stamp its metadata onto the current row) and load the
    // latest requested track instead.
    if (m_pending_load_active) {
        Debug::log("loader", "Discarding superseded load result; issuing pending request.");
        delete new_stream;
        m_pending_load_active = false;
        requestTrackLoad(m_pending_load_path);
        return;
    }

    // Take ownership of the new stream from the loader thread.
    std::unique_ptr<Stream> owned_new_stream(new_stream); // Take ownership immediately
    const bool recreate_audio = !canReuseAudioForStream(audio.get(), owned_new_stream.get());

    // Another track replaces a station: its song counts if heard long enough.
    scrobbleLiveTitleOnLeaving();
    /*
     * The stream being replaced may be a station stalled in a read, which the
     * swap below would wait out: abort it, as it is going anyway.
     */
    if (stream) {
        stream->abortIO();
    }

    try {
        if (recreate_audio) {
            Debug::log("audio", "Track load changed audio format, recreating Audio object.");
            audio.reset();
            audio = std::make_unique<Audio>(std::move(owned_new_stream),
                                            fft.get(),
                                            mutex.get(),
                                            std::move(primed_samples),
                                            primed_eof);
            audio->setVolume(m_volume);
            applySpectrumFeed();
            applyAudioPowerSaver();
            applyEqStateToAudio();
        } else {
            Debug::log("audio", "Track load reusing existing Audio device.");
            audio->setStream(std::move(owned_new_stream), std::move(primed_samples), primed_eof);
        }
    } catch (const std::exception& e) {
        const std::string error_message = std::string("Audio initialization failed: ") + e.what();
        Debug::log("audio", "Player::handleTrackLoadSuccessEvent(): ", error_message);
        stream = nullptr;
        m_num_tracks_in_current_stream = 0;
        showNotification(error_message, NotificationType::Error);
        if (!handleUnplayableTrack()) {
            stop();
            updateInfo(false, toUtf8TagString(error_message));
        }
        return;
    }

    // Update the player's current stream pointer to reflect the one now owned by Audio
    // This is a raw pointer, for read-only access by Player.

    // Update lyrics widget with new track's lyrics
    if (m_lyrics_widget && new_stream) {
        auto lyrics = new_stream->getLyrics();
        if (lyrics && lyrics->hasLyrics()) {
            Debug::log("lyrics", "Player: Setting lyrics widget with ", lyrics->getLines().size(), " lyric lines");
        } else {
            Debug::log("lyrics", "Player: No lyrics available for current track");
        }
        m_lyrics_widget->setLyrics(lyrics);
    }
    stream = audio->getCurrentStream();
    refreshMediaInfoWindow();
    refreshAlbumArt();

    // Replace the playlist entry's metadata with the track's live tags, so any
    // stale EXTINF carried in from an .m3u is corrected once the file loads.
    updatePlaylistRowFromStream();

    updateInfo();
    // Ensure audio is unpaused after everything is set up
    if (audio) audio->play(true);
    state = PlayerState::Playing;
    updateTaskbarPlayState();

    // Start scrobbling for the new track
    startScrobblingForStream();

#ifdef HAVE_DBUS
    if (m_mpris_manager) {
        m_mpris_manager->updatePlaybackStatus(PsyMP3::MPRIS::PlaybackStatus::Playing);
        if (stream) {
            m_mpris_manager->updateMetadata(
                stream->getArtist().to8Bit(true),
                stream->getTitle().to8Bit(true),
                stream->getAlbum().to8Bit(true),
                static_cast<uint64_t>(stream->getLength()) * 1000,
                mprisArtUrl(stream)
            );
        }
    }
#endif
#ifdef PSYMP3_MAC_NOWPLAYING
    publishMacNowPlaying();
#endif
#ifdef _WIN32
    if (system) system->announceNowPlaying(stream->getArtist(), stream->getTitle(), stream->getAlbum());
#endif
}

void Player::handleTrackLoadFailureEvent(TrackLoadResult* result) {
    TagLib::String error_msg = result->error_message;
    delete result; // Free the result struct

    m_loading_track = false; // Loading complete

    Debug::log("loader", "Player: Failed to load track: ", error_msg.to8Bit(true));

    // A stop/clear during the load cancels any follow-up; don't skip-advance.
    if (m_cancel_inflight_load) {
        m_cancel_inflight_load = false;
        m_pending_load_active = false;
        return;
    }
    // A newer navigation superseded this (failed) request: issue the latest.
    if (m_pending_load_active) {
        m_pending_load_active = false;
        requestTrackLoad(m_pending_load_path);
        return;
    }

    // Robust playlist handling: skip unplayable tracks
    if (!handleUnplayableTrack()) {
        // All tracks exhausted or stopping due to end of playlist
        stop();
        updateInfo(false, "All tracks in playlist are unplayable.");
    }
}

void Player::handleTrackPreloadSuccessEvent(TrackLoadResult* result) {
    // A newer request can supersede this preload while it was in flight: a
    // PlayNow (requestTrackLoad) sets m_loading_track and clears
    // m_preloading_track. In that case this stream is for the wrong track;
    // discard it instead of repopulating m_next_stream and later seamless-
    // swapping to a stale track (which also desyncs the playlist).
    if (!m_preloading_track || m_loading_track) {
        Debug::log("loader", "Discarding stale preload result (superseded by a newer request).");
        delete result->stream;
        delete result;
        return;
    }

    // Store the preloaded stream for seamless transition
    m_preloading_track = false;
    m_next_stream.reset(result->stream); // Take ownership of the preloaded stream
    // Carry the chained-stream track count forward (the swap handler moves it
    // into m_num_tracks_in_current_stream) so playlist advancement matches.
    m_num_tracks_in_next_stream = result->num_chained_tracks;
    m_next_stream_primed_samples = std::move(result->primed_samples);
    m_next_stream_primed_eof = result->primed_eof;
    Debug::log("loader", "Track preloaded successfully for seamless transition.");
    delete result; // Free the result struct but keep the stream
}

void Player::handleTrackPreloadFailureEvent(TrackLoadResult* result) {
    /*
     * Handle preload failure - no seamless transition possible. Don't retry
     * for this track: a retry was requested every frame, and each pending one
     * held off the end-of-track check, so a track whose successor would not
     * open (a deleted file, a share that is gone) sat at its end forever. The
     * track now ends normally and nextTrack() skips the unplayable successor.
     * A failure from a preload a newer load superseded says nothing about
     * the track playing now.
     */
    if (m_preloading_track && !m_loading_track) {
        m_preload_failed = true;
    }
    m_preloading_track = false;
    m_next_stream_primed_samples.clear();
    m_next_stream_primed_eof = false;
    Debug::log("loader", "Failed to preload track: ", result->error_message.to8Bit(true));
    delete result;
}

/**
 * @brief Follow a live stream to its new format: the old device has played
 *        out what it had; a new one opens at the stream's new rate and
 *        channels and takes the same stream on, from the new link's first
 *        frame. Volume, equalizer and play state carry over.
 */
void Player::reopenAudioForFormatChange()
{
    if (!audio) return;
    std::shared_ptr<Stream> owned = audio->releaseStream();
    if (!owned) return;
    audio.reset(); // the device at the old format closes
    owned->acknowledgeFormatChange();
    try {
        audio = std::make_unique<Audio>(owned, fft.get(), mutex.get());
    } catch (const std::exception& e) {
        Debug::log("audio", "Player: could not open the audio device at the stream's new format: ", e.what());
        stream = nullptr;
        if (!handleUnplayableTrack()) {
            stop();
        }
        return;
    }
    audio->setVolume(m_volume);
    applySpectrumFeed();
    applyAudioPowerSaver();
    applyEqStateToAudio();
    stream = audio->getCurrentStream();
    if (state == PlayerState::Playing) {
        audio->play(true);
    }
    Debug::log("audio", "Player: the stream changed format; audio device reopened at " +
               std::to_string(audio->getRate()) + " Hz, " + std::to_string(audio->getChannels()) + " ch");
}

void Player::handleRunGuiIterationEvent() {
    // Liveness stamp for the Unlimited-FPS watchdog in AppLoopTimer.
    s_last_gui_iteration_tick.store(SDL_GetTicks(), std::memory_order_relaxed);
#ifdef HAVE_DBUS
    // Pump incoming MPRIS D-Bus method calls / property requests on the main
    // thread (~30 Hz via the app-loop timer). Handlers call non-thread-safe
    // Player methods, so this must run here rather than on a worker thread.
    if (m_mpris_manager) {
        m_mpris_manager->processEvents();
    }
#endif
    if (updateGUI()) {
        // Track has ended.
        if (stream && stream->hasPendingFormatChange()) {
            // Not the end: a station changed rate or channels. Follow it.
            reopenAudioForFormatChange();
        } else if (m_loop_mode == LoopMode::One && stream && stream->isLive()) {
            /*
             * A station that ended (lost past its reconnections, or a link it
             * could not follow) has no beginning to seek to: the seek was
             * refused every frame and the player sat silent. Repeating it is
             * tuning in again.
             */
            requestTrackLoad(playlist->getTrack(playlist->getPosition()));
        } else if (m_loop_mode == LoopMode::One) {
            // Loop current track by seeking to the beginning.
            seekToInternal(0, false);
        } else if (m_next_stream) {
            // A track was preloaded, perform seamless swap.
            synthesizeUserEvent(TRACK_SEAMLESS_SWAP, nullptr, nullptr);
        } else {
            // No preloaded track, use the old method.
            nextTrack(m_num_tracks_in_current_stream > 0 ? m_num_tracks_in_current_stream : 1);
        }
    }
    // Unlimited FPS: queue the next iteration ourselves instead of waiting for
    // the timer, so the loop runs as fast as frames can render. Input events
    // that arrived while this frame rendered are already ahead of the new event
    // in the queue, so the UI stays responsive.
    if (s_unlimited_fps.load(std::memory_order_relaxed) && !dialogOpen)
        synthesizeUserEvent(RUN_GUI_ITERATION, nullptr, nullptr);
}
