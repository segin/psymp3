/*
 * player.h - player singleton class header.
 * This file is part of PsyMP3.
 * Copyright © 2011-2025 Kirn Gill <segin2005@gmail.com>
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

#ifndef PLAYER_H
#define PLAYER_H

// No direct includes - all includes should be in psymp3.h

#ifdef HAVE_DBUS
namespace PsyMP3 {
namespace MPRIS {
    class MPRISManager;
}
}
#endif

// A struct to hold options parsed from the command line.
// This provides a clean way to pass configuration into the Player class.
struct PlayerOptions {
    int scalefactor = 2;
    float decayfactor = 1.0f;
    FFTMode fft_mode = FFTMode::Original;
    bool automated_test_mode = false;
    bool unattended_quit = false;
    bool show_mpris_errors = true;
    std::vector<std::string> files;
};

struct atdata {
    Stream *stream;
    FastFourier *fft;
    std::mutex *mutex;
};

/* PsyMP3 main class! 
 * 
 * The Player class is the central coordinator for PsyMP3, managing audio playback,
 * user interface, and external integrations including MPRIS (Media Player Remote
 * Interfacing Specification) for desktop media control integration.
 * 
 * MPRIS Integration:
 * - Automatically initializes MPRIS support when D-Bus is available
 * - Provides graceful degradation when D-Bus is unavailable
 * - Updates MPRIS state on playback changes (play, pause, stop, seek)
 * - Exposes metadata and position information to desktop media controls
 * - Thread-safe integration following the public/private lock pattern
 * 
 * The MPRIS integration is conditionally compiled based on HAVE_DBUS and will
 * not affect functionality when D-Bus support is not available.
 */

class Player
{
    public:
        friend class System;
#ifdef HAVE_DBUS
        friend class PsyMP3::MPRIS::MPRISManager;
#endif
        Player();
        ~Player();
        void Run(const PlayerOptions& options);
        static Uint32 AppLoopTimer(void* param, SDL_TimerID timerID, Uint32 interval);
        static Uint32 AutomatedTestTimer(void* param, SDL_TimerID timerID, Uint32 interval);
        static Uint32 AutomatedQuitTimer(void* param, SDL_TimerID timerID, Uint32 interval);
        /* SDL event synthesis */
        // Returns true if the event was queued; false if SDL dropped it (e.g.
        // queue full). Callers that pass a heap-owned payload must check this.
        static bool synthesizeUserEvent(int uevent, void *data1, void *data2);
        static void synthesizeKeyEvent(SDL_Keycode kpress);
        /* state management */

        // Data structure for asynchronous track loading results
        enum class LoadRequestType {
            PlayNow,        // Standard load and play
            Preload,        // Load but don't play
            PreloadChained  // Load a chain but don't play
        };

        struct TrackLoadRequest {
            LoadRequestType type;
            TagLib::String path; // For PlayNow and Preload
            std::vector<TagLib::String> paths; // For PreloadChained
        };

        struct TrackLoadResult {
            LoadRequestType request_type; // What kind of request was this?
            Stream* stream;
            TagLib::String error_message;
            size_t num_chained_tracks; // How many tracks are in this stream (for playlist advancement)
            std::vector<AudioSample> primed_samples;
            bool primed_eof = false;
        };

        // Asynchronous track loading
        void requestTrackLoad(TagLib::String path);
        void requestTrackPreload(const TagLib::String& path);
        void requestChainedStreamLoad(const std::vector<TagLib::String>& paths);
        void loaderThreadLoop();

        /**
         * @brief Give up the load in flight, if any: abort the stream
         *        connections it has open, so a stalled station does not hold
         *        the loader until its stall check gives up. Its result then
         *        arrives as a failure, which the load handlers already treat
         *        as superseded or cancelled.
         */
        void abortInflightLoad();
        void playlistPopulatorLoop(const std::vector<std::string>& args);

        void nextTrack(size_t advance_count = 1);
        void prevTrack(void);
        bool canGoNext() const;
        bool canGoPrevious() const;
        bool stop(void);
        bool pause(void);
        bool play(void);
        bool playPause(void);
        void setLoopMode(LoopMode mode);
        LoopMode getLoopMode() const;
        void openTrack(TagLib::String path);
        void seekTo(unsigned long pos);
        bool canSeek() const;
        static std::atomic<bool> guiRunning;
        // Set while a modal native file chooser is up. The dialog blocks the main
        // thread outside updateGUI(), so guiRunning stays false and cannot stop
        // AppLoopTimer from backlogging RUN_GUI_ITERATION events; this flag does.
        static std::atomic<bool> dialogOpen;
        // App-loop timer period in ms, returned by AppLoopTimer so the redraw
        // cadence (target FPS) can be changed live. 33ms ~= 30 FPS by default.
        static std::atomic<Uint32> s_app_loop_interval_ms;
        // Unlimited Target FPS: handleRunGuiIterationEvent() re-queues the next
        // RUN_GUI_ITERATION itself as soon as a frame completes, and AppLoopTimer
        // degrades to a watchdog that restarts that chain if it ever dies (e.g.
        // a dropped event). s_last_gui_iteration_tick is the watchdog's liveness
        // signal, stamped at the start of every GUI iteration.
        static std::atomic<bool> s_unlimited_fps;
        static std::atomic<Uint32> s_last_gui_iteration_tick;
        static constexpr Uint32 kUnlimitedWatchdogMs = 500;
        
        // MPRIS Error Notification
        void toggleMPRISErrorNotifications();

        enum class NotificationType {
            Info,
            Warning,
            Error,
            MPRISError
        };

        void showNotification(const std::string& message, NotificationType type);

        // Robust playlist handling
        bool handleUnplayableTrack();
        bool findFirstPlayableTrack();
        
        // Last.fm scrobbling helpers
        void checkScrobbling();
        void startTrackScrobbling();
        void submitNowPlaying(); 

        void setVolume(double volume);
        double getVolume() const;

        void setShuffle(bool shuffle);
        bool getShuffle() const;
        /** @brief Turn Avoid Dupes on or off, with a toast. */
        void setAvoidDupes(bool avoid);
        /** @brief Whether shuffle skips a next track that repeats the current one. */
        bool getAvoidDupes() const;

        // Named player actions shared by the keyboard shortcuts and the menu
        // bar. Each corresponds to a former inline case in handleKeyPress; the
        // menu invokes these directly rather than injecting synthetic key events.
        void volumeUp();                    // +5% (Up / Playback>Volume Up)
        void volumeDown();                  // -5% (Down / Playback>Volume Down)
        void setIntensity(int factor);      // spectrum scale factor (1-4 keys)
        void setDelay(float factor);        // spectrum decay factor (Z/X/C)
        void setFFTMode(FFTMode mode);      // set + toast + refresh
        /** @brief Under Power Saver, shows a toast and returns true: the spectrum's settings are locked. */
        bool spectrumLockedByPowerSaver();
        void setTargetFps(int fps);         // redraw cadence: 30/60/120 + persist
        void cycleFFTMode();                // F key: advance to the next mode
        void cycleLoopMode();               // E key: None -> All -> One -> None
        void toggleZoom();                  // G key: 1x <-> 2x pixel doubling

        // True when the build has a native file-chooser toolkit. Gates the
        // enabled state of the file-chooser menu items and Playlist Manager
        // Add buttons. Public: driven by the menu bar and the manager client.
        bool hasFileDialog() const;

        // --- Playlist Manager (Shift+P window) backing operations ---
        // These are public because the window's client widget (defined outside
        // the Player class) drives them.
        // Display labels ("artist - title", or the file's basename) for every
        // playlist entry, in playlist order.
        std::vector<TagLib::String> playlistManagerLabels() const;
        // The playlist's current position, or -1 when the playlist is empty.
        long playlistManagerCurrentIndex() const;
        // Track-list change counter, so the manager can detect external edits.
        uint64_t playlistGeneration() const;
        // Path of the track at an index (empty if out of range), and the index of
        // a track by path (-1 if absent) — lets the manager re-find a selected
        // track after its index shifts (an insert/remove elsewhere).
        TagLib::String playlistPathAt(long index) const;
        long playlistIndexOfPath(const TagLib::String& path) const;
        // Remove / move entries first..last as a block (moving the first of them
        // to `to`) and refresh the "Playlist n/N" label.
        void playlistManagerRemove(long first, long last);
        void playlistManagerMove(long first, long last, long to);
        // Jump playback to the given playlist index (double-click in the manager).
        void playlistManagerJumpTo(long index);
        // Copy the entry's file path (made absolute) or URL to the clipboard,
        // as a saved playlist would write it, with a toast saying how it went.
        void playlistManagerCopyPath(long index);
        // Open the file chooser and queue the chosen track(s) next / at the end.
        // No-ops with a toast when built without native file-dialog support.
        void playlistManagerAddNext();
        void playlistManagerAddEnd();
        // Open the URL dialog and queue the entered URL next / at the end.
        void playlistManagerAddUrlNext();
        void playlistManagerAddUrlEnd();
        // Load an .m3u/.m3u8 playlist, replacing the current playlist and playing
        // its first track. Save the current playlist as extended M3U8 (UTF-8).
        void playlistManagerLoad();
        void playlistManagerSave();

        // "Persist Playlist" session option (Playlist Manager > File). When on,
        // the current playlist is saved on exit and reloaded on the next launch.
        bool getPersistPlaylist() const { return m_persist_playlist; }
        void togglePersistPlaylist();

        // "Show Debug" (Settings menu): gates the scale/decay/FFT-mode/FPS
        // overlay labels in the top-right corner. Persisted in psymp3.conf.
        void toggleShowDebug();

        // Keyboard focus traversal (Tab/Shift+Tab) across the active window's
        // controls, and Enter's fallback to that window's default button.
        bool focusNextWidget(bool backwards);
        bool activateDefaultButton();
        // Alt+<key>: focus the control named by the active window's label
        // whose mnemonic is `key` (Label::setMnemonicTarget). False if none.
        bool focusMnemonicTarget(int key);
        // Move keyboard focus to `target` (a button, list view, text input,
        // combo box, checkbox or radio button), taking it from whichever
        // control had it.
        void focusWidget(Widget* target);
        // The focused control of each focusable class (button, list view,
        // text input, combo box, checkbox, radio button), or nullptr.
        static std::array<Widget*, 6> focusedControls();
        // After a mouse-down has been dispatched, given the focus before it:
        // a control that took focus keeps it alone; otherwise a control still
        // focused keeps focus if the click was inside its (active) window,
        // as in a Windows dialog, and loses it anywhere else.
        void settleClickFocus(const std::array<Widget*, 6>& before, int x, int y);

    protected:
        PlayerState state;
        PlayerState m_state_before_seek;
    private:

        void updateState(Stream*& current_stream, unsigned long& current_pos_ms, unsigned long& total_len_ms, TagLib::String& artist, TagLib::String& title);
        void renderSpectrum();
        void renderOverlay(Stream* current_stream, unsigned long current_pos_ms);
        /**
         * @brief Draws the widget tree, the pause bubble, the windows and any
         *        open menu into the frame, within its clip rect.
         * @param pause_opacity The pause bubble's opacity this frame.
         */
        void composeFrame(float pause_opacity);
        /** @brief Where the pause bubble sits in the frame. */
        Rect pauseBubbleRect() const;

        bool updateGUI();
        bool handleWindowEvent(const SDL_WindowEvent& event);
        bool handleKeyPress(const SDL_keysym& keysym);
#ifdef HAVE_FILEDIALOG
        // Ctrl+O: multi-select native chooser; REPLACE the playlist with the
        // chosen tracks and play from the first one.
        void openTracksReplacingPlaylist();
        // "I": queue the chosen track(s) to play right after the current track.
        void queueTracksNext();
        // Queue the chosen track(s) at the end of the playlist.
        void queueTracksEnd();
        // "L": single-select native chooser; play the chosen file in place of the
        // current track without modifying the playlist (forgotten on next change).
        void openTemporaryTrackDialog();
#endif
        // Where queued tracks land, resolved when they are inserted (after any
        // chooser or URL dialog closes) so a track transition while it was open
        // can't leave a stale index.
        enum class QueueMode { AfterCurrent, AtEnd };
#ifdef HAVE_FILEDIALOG
        // Shared chooser for the queue actions: queuePaths() on the chosen files.
        void queueTracks(QueueMode mode, const char* dialog_title);
#endif
        // Insert the (playlist-expanded) paths or URLs per `mode`; if nothing is
        // playing, start with the first queued track, otherwise leave the
        // current track playing.
        void queuePaths(QueueMode mode, const std::vector<std::string>& paths);
        // File > Open URL...: replace the playlist with the entered URL and play it.
        void openUrl();
        // The URL dialog: "URL:", a text field, OK and Cancel. OK (or Enter)
        // passes the trimmed text to on_ok if it contains "://"; otherwise a
        // toast says it isn't a URL and the dialog stays open. One at a time: a
        // second request replaces the first.
        void showUrlDialog(const std::string& title, std::function<void(const std::string&)> on_ok);
        void closeUrlDialog();
        WindowFrameWidget* m_url_dialog = nullptr; // owned by m_random_windows
        // Set when an open menu consumed the current key-down (reset by the
        // next one): the SDL text input for that key must not reach a text
        // field, even though picking a mnemonic may have closed the menu.
        bool m_swallow_text_input = false;
        // SDL3 wheel deltas are floats: a touchpad or high-resolution wheel
        // sends fractions of a notch, gathered here until they make whole
        // ones (SDL's own integer_y needs 3.2.12; we accept any SDL 3).
        float m_wheel_accum = 0.0f;
        // Replace the playlist with the given (playlist-expanded) paths and
        // play from the first resulting track; shared tail of the Ctrl+O
        // chooser and drag-and-drop. No-op if the expansion yields nothing.
        void openPathsReplacingPlaylist(const std::vector<std::string>& paths);
        // SDL_EVENT_DROP_COMPLETE: commit the accumulated drop batch. Inserts at
        // the Playlist Manager's hovered gap when the drop landed on its list;
        // otherwise replaces the playlist like "Open".
        void openDroppedPaths();
        // Live drop bar: map an SDL drop point (window pixels) to an insertion
        // gap in the open Playlist Manager's list, returning false if the point
        // is not over that list. Drives both the hover indicator and the insert.
        bool dropPointToListGap(float win_x, float win_y, int& out_gap) const;
        // Recompute m_pm_drop_gap and the list's blue insertion bar from an SDL
        // drop point (window pixels); clears both when not over the list.
        void updateDropIndicator(float win_x, float win_y);
        // Empty the playlist and stop playback.
        void clearPlaylist();
#ifdef _WIN32
        // Native Win32 menu bar (Windows build only). File / Settings menus
        // mirroring the I, L, F, ZXC and 1-4 keys.
        void installWin32Menu();
        void handleWin32MenuCommand(unsigned int cmd_id);
        void syncWin32MenuState(); // reflect current fft mode / delay / intensity as radio checks
        // SDL3: native window messages arrive through this hook (installed via
        // SDL_SetWindowsMessageHook) instead of SDL_SYSWMEVENT.
        static bool SDLCALL win32MessageHook(void* userdata, MSG* msg);
#endif
        // Reflect Playing vs. not on the Windows taskbar thumbnail-toolbar
        // play/pause button. Compiles to a no-op off Windows, so call sites need
        // no #ifdef. Cheap and safe to call on every play-state transition.
        void updateTaskbarPlayState();
        void handleMouseButtonDown(const SDL_MouseButtonEvent& event);
        void handleMouseMotion(const SDL_MouseMotionEvent& event);
        void handleMouseButtonUp(const SDL_MouseButtonEvent& event);
        bool handleUserEvent(const SDL_UserEvent& event);
        void handleStartFirstTrackEvent();
        void handleDoNextTrackEvent();
        void handleDoPrevTrackEvent();
        void handleTrackLoadSuccessEvent(TrackLoadResult* result);
        void handleTrackLoadFailureEvent(TrackLoadResult* result);
        void handleTrackPreloadSuccessEvent(TrackLoadResult* result);
        void handleTrackPreloadFailureEvent(TrackLoadResult* result);
        void handleRunGuiIterationEvent();

        /**
         * @brief A live stream changed sample rate or channels and has played
         *        out the old format: take it back from the audio device, open
         *        one at its new format, and play on -- no reconnection.
         */
        void reopenAudioForFormatChange();
        void handleTrackSeamlessSwapEvent();
        void handleDoSavePlaylistEvent();
        void handleShowNotificationEvent(std::pair<std::string, NotificationType>* data);

#ifdef PSYMP3_MAC_NOWPLAYING
        /**
         * @brief Carry out a command from macOS's media controls (Now
         *        Playing, the media keys): play, pause, next, a seek...
         * @param command     A PsyMP3::Core::MacNowPlaying::Command, as an integer.
         * @param position_ms The position a seek goes to.
         */
        void handleMediaCommandEvent(intptr_t command, uint64_t position_ms);

        /**
         * @brief Tell macOS's Now Playing what plays, where, and whether it
         *        plays. Called wherever MPRIS is told.
         */
        void publishMacNowPlaying();
#endif
#ifdef PSYMP3_MAC_MENUBAR
        /**
         * @brief Mirror the main menus in the macOS menu bar.
         * @param menus Their names and items (MenuBarWidget::menus()).
         */
        void installMacMenuBar(const std::vector<std::pair<std::string, std::vector<PsyMP3::Widget::UI::MenuItem>>>& menus);

        /**
         * @brief Run the macOS menu bar item with @p id.
         * @param id Its id, from installMacMenuBar().
         */
        void runMacMenuItem(int id);
#endif
        void handleDoSetLoopModeEvent(LoopMode mode);
        void handleKeyUp(const SDL_keysym& keysym);
        void showToast(const std::string& message, Uint32 duration_ms = 2000);
        void seekToInternal(unsigned long pos, bool monitor_seek_errors);
        void updateInfo(bool is_loading = false, const TagLib::String& error_msg = "");
        void applyDebugLabels(); // set or blank the debug overlay per m_show_debug
        
        // Initialization and cleanup
        bool Initialize(const PlayerOptions& options);
        void EventLoop();
        void Cleanup();

        // Window management methods
        void renderWindows();
        bool handleWindowMouseEvents(const SDL_Event& event);
        // Route a wheel notch to the window under (mouse_x, mouse_y); returns true
        // when a window (which occludes the desktop) is under the cursor.
        bool handleWindowMouseWheel(int mouse_x, int mouse_y, int delta);
        bool windowOwnsMouseCapture() const;
        bool desktopOwnsMouseCapture() const;
        void toggleTestWindowH();
        void toggleTestWindowB();
        void togglePlaylistManager();
        void createRandomWindows();

        std::unique_ptr<Display> screen;
        std::unique_ptr<Playlist> playlist;
        std::unique_ptr<Font> font;
        std::unique_ptr<Font> m_large_font;
        
        Stream* stream = nullptr;
        std::unique_ptr<Stream> m_next_stream; // Slot for the pre-loaded next track
        std::vector<AudioSample> m_next_stream_primed_samples;
        bool m_next_stream_primed_eof = false;
        /* Set when preloading the next track failed during the current track,
           so it is not retried every frame (which held the track at its end
           forever); cleared when another track starts. Main thread only. */
        bool m_preload_failed = false;
        size_t m_num_tracks_in_next_stream = 0; // How many playlist entries the next stream represents
        size_t m_num_tracks_in_current_stream = 0; // How many playlist entries the current stream represents

        std::unique_ptr<std::mutex> mutex;
        std::unique_ptr<FastFourier> fft;
        std::unique_ptr<Audio> audio;
        std::unique_ptr<System> system;
#ifdef HAVE_DBUS
        std::unique_ptr<PsyMP3::MPRIS::MPRISManager> m_mpris_manager;  // MPRIS integration for desktop media controls
#endif
        struct atdata ATdata;
        int scalefactor = 2;
        float decayfactor = 1.0f;
#ifdef _WIN32
        // HMENU handles for the three Settings submenus (kept as void* so the
        // header needn't pull in <windows.h>); used to update the radio checks.
        void* m_win32_fft_menu = nullptr;
        void* m_win32_delay_menu = nullptr;
        void* m_win32_intensity_menu = nullptr;
#endif

        // Last.fm scrobbling
        std::unique_ptr<LastFM> m_lastfm;
        std::unique_ptr<DiscordPresence> m_discord;
        Uint32 m_track_start_time = 0;  // SDL ticks when current track started
        bool m_track_scrobbled = false; // Flag to ensure we only scrobble once per track

        // Internet radio: each announced title is scrobbled as a track of
        // its own. These describe the title playing now.
        uint64_t m_seen_meta_generation = 0;  // the stream's count when last seen
        bool m_stream_title_changed = false;  // set under the mutex, handled after it
        /** @brief The stream's artwork count when last seen (Stream::getArtworkGeneration()). */
        uint64_t m_seen_art_generation = 0;
        /** @brief Set under the mutex when a live stream's picture changed; handled after it. */
        bool m_stream_art_changed = false;

        /**
         * @brief A live stream's picture changed: show it in the album art
         *        window and Album Art Mode, and send it over MPRIS. Runs on
         *        the GUI thread, outside the mutex.
         */
        void onStreamArtworkChanged();
        bool m_live_first_title = true;       // joined mid-song: scrobbled only after 4 min
        bool m_live_awaiting_first_title = false; // opened before any title was announced
        bool m_live_title_is_music = true;
        TagLib::String m_live_scrobble_artist;
        TagLib::String m_live_scrobble_title;
        TagLib::String m_live_scrobble_album;
        time_t m_live_title_started_at = 0;   // wall clock, for the scrobble's timestamp
        /** @brief Samples played when the live title began: paused time does not count toward its scrobble. */
        uint64_t m_live_title_start_samples = 0;
        /** @brief The live title last scrobbled, so one re-announced after a spot is not scrobbled again. */
        TagLib::String m_last_live_scrobble;
        /** @brief When m_last_live_scrobble was scrobbled (wall clock). */
        time_t m_last_live_scrobble_at = 0;
        /** @brief The live title's length as the station announced it (iHeart), or 0. */
        uint64_t m_live_title_length_ms = 0;

        /**
         * @brief How long the current live title must have played to be
         *        scrobbled. With its length known, Last.fm's own rule: half
         *        of it or 4 minutes, whichever is less (never, under 30 s).
         *        Without: 30 s if it was heard from its start to its end,
         *        else 4 minutes.
         * @param heard_to_end Whether the next title has begun, so this one
         *        was heard to its end.
         * @return Milliseconds; UINT64_MAX for never.
         */
        uint64_t liveScrobbleThresholdMs(bool heard_to_end) const;

        /**
         * @brief Leaving the live stream (stop, another track, quit): scrobble
         *        the title playing now if it has played long enough, rather
         *        than lose it.
         */
        void scrobbleLiveTitleOnLeaving();

        /**
         * @brief How long the current live title has played -- audio out,
         *        not wall time, so a pause does not count.
         * @return Milliseconds.
         */
        uint64_t liveTitlePlayedMs() const;

        /**
         * @brief Note the live stream's current title as the one now playing,
         *        for scrobbling when it ends.
         * @param first true for the first title after the stream opened.
         */
        void beginLiveTitle(bool first);

        /**
         * @brief Scrobble the live title, if it is music with an artist and
         *        has played long enough (liveScrobbleThresholdMs()).
         * @param heard_to_end Whether it has ended (the next title began),
         *        rather than being cut off or still playing.
         */
        void scrobbleFinishedLiveTitle(bool heard_to_end = true);

        /**
         * @brief The live stream announced a new title: scrobble the last one,
         *        then show the new one -- labels, caption, MPRIS, Discord and
         *        Last.fm now-playing. Runs on the GUI thread, outside the mutex.
         */
        void onStreamTitleChanged();

        /**
         * @brief Write the playing stream's metadata into its playlist row:
         *        tags for a file, the station's name for internet radio.
         */
        void updatePlaylistRowFromStream();

        /**
         * @brief Start scrobbling for a stream that has just begun playing;
         *        a live stream's titles each count as a track.
         */
        void startScrobblingForStream();
        
        // For progress bar dragging
        bool m_is_dragging = false;
        Uint32 m_drag_start_time = 0;
        // Last pointer position in logical coords (from motion events), used to
        // route wheel events, which don't carry a reliable position themselves.
        int m_last_mouse_x = 0;
        int m_last_mouse_y = 0;
        Uint16 m_drag_start_x = 0;
        unsigned long m_drag_position_ms = 0;
        
        // For keyboard seeking. The scrub target advances by wall-clock time
        // (framerate-independent) and the actual, expensive seek is throttled;
        // m_seek_last_tick_ms times the advance, m_seek_last_exec_ms the throttle.
        uint8_t m_seek_direction = 0;
        unsigned long m_seek_position_ms = 0;
        uint32_t m_seek_last_tick_ms = 0;
        uint32_t m_seek_last_exec_ms = 0;

        // UI Widget tree
        Widget* m_ui_root; // Reference to ApplicationWidget singleton
        std::map<std::string, Label*> m_labels; // Non-owning pointers for quick access (owned by ApplicationWidget)
        
        // Spectrum analyzer widget (non-owning pointer - owned by ApplicationWidget)
        SpectrumAnalyzerWidget* m_spectrum_widget;
        MenuBarWidget* m_menu_bar = nullptr; // in-app menu bar (non-owning; owned by ApplicationWidget)
        
        // Progress bar widget (non-owning pointer - owned by progress frame widget which is owned by ApplicationWidget)
        PlayerProgressBarWidget* m_progress_widget;

        // Repeat/Shuffle status indicators above the progress bar (non-owning;
        // owned by the HUD panel).
        PlaybackIndicatorsWidget* m_playback_indicators = nullptr;

        // Overlay widgets
        LyricsWidget* m_lyrics_widget = nullptr;
        // The "PAUSED" bubble, text and all, built on first use; and its fade:
        // which way it is going, since when, and from what opacity (0..1).
        std::unique_ptr<Surface> m_pause_bubble;
        bool m_pause_shown = false;
        Uint32 m_pause_fade_start_ms = 0;
        float m_pause_fade_anchor = 0.0f;
        float m_pause_drawn_opacity = 0.0f; // the bubble's opacity in the frame as last composed
        FadingWidget* m_seek_left_indicator = nullptr;
        FadingWidget* m_seek_right_indicator = nullptr;

        // Loader thread members
        std::thread m_loader_thread;
        std::atomic<bool> m_loader_active;
        std::queue<TrackLoadRequest> m_loader_queue;
        std::mutex m_loader_queue_mutex;
        std::condition_variable m_loader_queue_cv;
        std::atomic<bool> m_loading_track;
        std::atomic<bool> m_preloading_track;
        // Supersede/cancel bookkeeping for in-flight PlayNow loads (main thread
        // only). When a navigation request arrives while a load is in flight it
        // is recorded here and issued when the load settles, so the playlist
        // cursor (advanced by the caller) can't desync from the loaded track.
        // m_cancel_inflight_load is set by stop()/clearPlaylist() so a load
        // completing after a stop does not resurrect playback.
        bool m_pending_load_active = false;
        bool m_cancel_inflight_load = false;
        // The stream connections of the load in flight (loader thread), so
        // abortInflightLoad() can give them up; null between loads.
        std::shared_ptr<PsyMP3::IO::HTTP::StreamAbortGroup> m_load_abort_group;
        std::mutex m_load_abort_mutex;
        TagLib::String m_pending_load_path;
        std::thread m_playlist_populator_thread;
        int m_navigation_direction = 1;
        int m_skip_attempts = 0;
        // Set when tracks are queued into an empty playlist while something
        // outside the playlist is playing: the cursor then denotes a track that
        // has not been played yet, so the next advance must load it rather than
        // step past it. Cleared by requestTrackLoad(), i.e. by any other load.
        bool m_cursor_unplayed = false;
        // Paths accumulated between SDL_EVENT_DROP_BEGIN and SDL_EVENT_DROP_COMPLETE, then
        // committed as one "Open" by openDroppedPaths().
        std::vector<std::string> m_dropped_paths;
        std::atomic<LoopMode> m_loop_mode;
        bool m_use_widget_mouse_handling = true;
        float m_volume = 0.75f;   // default 75%; overridden by psymp3.conf if present

        // Automated testing members
        bool m_automated_test_mode;
        bool m_unattended_quit;
        bool m_show_mpris_errors;
        int m_automated_test_track_count;
        SDL_TimerID m_automated_test_timer_id = 0;
        SDL_TimerID m_automated_quit_timer_id = 0;
        SDL_TimerID m_app_loop_timer_id = 0;

        // Random number generator
        std::mt19937 m_rng;

        // Test windows
        std::unique_ptr<WindowFrameWidget> m_test_window_h;
        std::unique_ptr<WindowFrameWidget> m_test_window_b;
        std::unique_ptr<WindowFrameWidget> m_test_window_p;
        // The Playlist Manager's list (non-owning; valid while m_test_window_p is
        // open) and the insertion gap under an in-progress external file drag
        // (-1 when the drag is not over the list). Used for the live drop bar;
        // the list auto-refreshes from the playlist generation counter after an
        // insert, so no client back-pointer is needed.
        ListViewWidget* m_pm_list = nullptr;
        int m_pm_drop_gap = -1;
        // Playlist position for a gap between rows of that list. The two are
        // the same until a search in the manager filters the list. Set while
        // the manager is open.
        std::function<int(int)> m_pm_gap_to_track;
        std::vector<std::unique_ptr<WindowFrameWidget>> m_random_windows;

        // Equalizer window (hosted in m_random_windows so it reuses the frame
        // render/mouse machinery; these are non-owning back-pointers) plus the
        // canonical EQ state, re-applied to each Audio like m_volume.
        WindowFrameWidget* m_eq_window = nullptr;
        WindowFrameWidget* m_lastfm_creds_window = nullptr;
        WindowFrameWidget* m_mediainfo_window = nullptr;
        std::vector<Label*> m_mediainfo_values; // dialog's value column, for live refresh
        WindowFrameWidget* m_albumart_window = nullptr;
        AlbumArtWidget* m_albumart_widget = nullptr; // the window's canvas, for live refresh
        AlbumArtWidget* m_visualizer_art = nullptr;  // Album Art Mode's canvas, over the spectrum
        bool m_album_art_mode = false;
        bool m_show_lyrics = true;
        EqualizerWindow*   m_eq_client = nullptr;
        std::array<float, Equalizer::kNumBands> m_eq_gains{};
        bool m_eq_enabled = false;
        // Display logical scale (1x/2x) loaded from psymp3.conf; applied to the
        // Display once it is created (loadSettings runs before that).
        int  m_pending_scale = 1;
        int  m_target_fps = 30;   // redraw cadence, 0 = unlimited; persisted in psymp3.conf
        // Wall-clock timestamp of the last spectrum fade application in
        // Unlimited FPS mode, where the fade strength is derived from measured
        // elapsed time instead of the fixed frame period. 0 = not yet primed.
        Uint32 m_unlimited_fade_last_ms = 0;
        /*
         * Settings -> Power Saver: draws at kPowerSaverFps whatever Target FPS
         * says (m_target_fps keeps the user's choice), computes no spectrum,
         * holds Album Art Mode on and refreshes the position every
         * kPowerSaverPositionMs. Persisted in psymp3.conf.
         */
        bool m_power_saver = false;
        static constexpr int kPowerSaverFps = 15;
        static constexpr Uint32 kPowerSaverPositionMs = 250;
        // When the position label and bar were last refreshed, and for which
        // stream, so Power Saver can hold them between refreshes.
        Uint32 m_position_shown_ms = 0;
        const Stream* m_position_shown_stream = nullptr;
        // Shared by setTargetFps() and loadSettings(): sets m_target_fps and
        // derives the app-loop timer state (period or unlimited watchdog).
        void applyTargetFps(int fps);
        /** @brief Sets the app-loop timer for the rate in effect: m_target_fps, or kPowerSaverFps under Power Saver. */
        void applyFrameRate();
        /** @brief Settings -> Power Saver: turns it on or off, saves and shows a toast. */
        void togglePowerSaver();
        /** @brief Whether the cover takes the spectrum's place: Album Art Mode, or Power Saver, which holds it on. */
        bool albumArtModeShown() const { return m_album_art_mode || m_power_saver; }
        /** @brief Whether the spectrum can be seen: not behind the cover, and the window not minimized, hidden or covered. */
        bool spectrumShown() const { return !albumArtModeShown() && !m_window_hidden; }
        /** @brief Has the audio callback compute the spectrum only while spectrumShown(). */
        void applySpectrumFeed();
        /** @brief Gives the audio its Power Saver buffering: a larger device buffer and a decoder that reads ahead in bursts. */
        void applyAudioPowerSaver();

        /*
         * Frame pacing. With nothing moving on screen, frames come every
         * kIdleFrameMs instead of at the frame rate in effect: under Power
         * Saver, while paused or stopped, and while the window cannot be
         * seen. Anything that moves (a toast, the pause bubble's fade,
         * scrolling text, the playing spectrum, a held seek key or mouse
         * button, input in the last kActiveAfterInputMs) or the last
         * kActiveBeforeEndMs of a track, for a prompt change of tracks,
         * brings the full rate back; input does so at once.
         */
        static constexpr Uint32 kIdleFrameMs = 250;
        static constexpr Uint32 kActiveAfterInputMs = 1000;
        static constexpr unsigned long kActiveBeforeEndMs = 2000;
        bool m_frame_idle = false;      // pacing at kIdleFrameMs now
        Uint32 m_last_input_ms = 0;     // last event other than the frame tick
        bool m_window_hidden = false;   // minimized, hidden or covered: nothing is drawn
        bool m_pause_fading = false;    // the pause bubble is part way through a fade
        /** @brief Decides from this frame whether the next ones can come at kIdleFrameMs, and switches the timer if that changed. */
        void updateFramePacing(bool animating, unsigned long pos_ms, unsigned long total_ms);
        /** @brief Notes input, and if frames were idle, brings the full rate back and runs a frame at once. */
        void noteInput();
        void toggleEqualizerWindow();
        void toggleLastFmCredentialsWindow();
        void toggleMediaInfoWindow();
        // Re-fill the Media Information dialog's value labels from the live
        // stream ("---" rows when stopped). No-op while the dialog is closed.
        void refreshMediaInfoWindow();
        std::vector<std::pair<std::string, std::string>> mediaInfoRows();
        void toggleAlbumArtWindow();
        // Playback -> Album Art Mode: the cover in place of the spectrum.
        void toggleAlbumArtMode();
        // Settings -> Show Lyrics (Y): whether the lyrics overlay is drawn.
        void toggleShowLyrics();
        // Give the live stream's cover to whichever of the Album Art window
        // and the Album Art Mode canvas is in use, and show that canvas or
        // the spectrum accordingly. A cover is decoded only for a view that
        // is showing, so this costs nothing with both off.
        void refreshAlbumArt();
        void toggleDiscordPresence();
        void updateDiscordPresence();
        void saveLastFmCredentials(const std::string& username, const std::string& password);
        void applyEqStateToAudio();

        // "About PsyMP3" dialog: a single instance owned by m_random_windows.
        // Shown from the Help > About menu item and the F1 key; non-owning
        // back-pointer used to avoid opening a second copy / to bring it forward.
        WindowFrameWidget* m_about_window = nullptr;
        void showAboutWindow();

        // Persistent user settings (volume, EQ gains/enabled) in psymp3.conf
        // under the config dir; loaded at construction, saved at shutdown.
        void loadSettings();
        void saveSettings() const;
        std::string sessionPlaylistPath() const;
        void persistPlaylistOnExit();  // save the playlist if the option is on

        // Persisted playback options. Shuffle/loop are applied once the playlist
        // exists (see the pending-* members), matching how zoom is deferred.
        bool m_persist_playlist = false;
        bool m_show_debug = false;
        bool m_pending_shuffle = false;
        bool m_pending_avoid_dupes = false;
        LoopMode m_pending_loop_mode = LoopMode::None;
        // Playlist index the user was at when the previous session shut down
        // (session_track in psymp3.conf, saved alongside session.m3u8).
        long m_session_track = 0;
        bool m_discord_presence = true; // discord_presence in psymp3.conf
        // One-shot resume target for the session-playlist reload: set to
        // m_session_track when the restore path arms the populator, consumed
        // by findFirstPlayableTrack(). -1 = normal startup, begin at entry 0.
        long m_restore_session_track = -1;
        bool m_session_playlist_saved = false; // avoid double-saving at teardown
        int m_random_window_counter = 0;

        // Deferred widget deletion
        std::vector<std::unique_ptr<Widget>> m_deferred_widgets;
        void processDeferredDeletions();
        void deferWidgetDeletion(std::unique_ptr<Widget> widget);
        
        /**
         * @brief Defer deletion of a widget owned by a unique_ptr member.
         * 
         * This method safely moves the widget from the specified unique_ptr into
         * the deferred deletion queue. The unique_ptr is reset to nullptr immediately,
         * but the actual deletion is deferred until the end of the current event loop
         * iteration, preventing use-after-free when a widget's callback triggers its
         * own destruction.
         * 
         * @tparam T Widget type (must derive from Widget)
         * @param ptr Reference to the unique_ptr member to be released
         */
        template<typename T>
        void deferDelete(std::unique_ptr<T>& ptr) {
            if (ptr) {
                // Move to deferred queue for safe deletion later
                m_deferred_widgets.push_back(std::move(ptr));
            }
        }
};

#endif // PLAYER_H
