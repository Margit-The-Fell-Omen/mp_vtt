#pragma once

#include "core/Database.h"
#include "core/Project.h"
#include "core/Settings.h"
#include "core/Storage.h"
#include "initiative/InitiativeTracker.h"
#include "notes/NoteManager.h"
#include "projection/ImageStore.h"
#include "projection/ProjectionWindow.h"
#include "app/LayoutManager.h"

#include <memory>
#include <string>

namespace ab {

namespace fs = std::filesystem;

class Application {
public:
    Application();
    ~Application();

    int run();

#if defined(__ANDROID__)
    bool initAndroid(void* nativeWindow);
    void frameAndroid();
    void shutdownAndroid();
#endif

private:
    bool init();
    bool initCore();
    bool initGraphics();
    void shutdown();
    void shutdownGraphics();
    void shutdownCore();
    void newFrame();
    void draw();
    void drawMenuBar();
    void drawNotesPanel();
    void requestNotesFolder();
    void requestImagesFolder();
    void drawProjectionPanel();
    void drawInitiativePanel();

    void openNotesFolder(const fs::path& path);
    void closeNotesFolder();
    void openImagesFolder(const fs::path& path);
    void selectNote(const std::string& relativePath);
    void requestOpenNote(const std::string& relativePath);
    void createNewNote();
    void beginRename(const std::string& relativePath);
    void doRename();
    void beginDelete(const std::string& relativePath);
    void doDelete();
    void requestQuit();
    void applySettingsTheme();
    void setTheme(const char* id);
    void cycleTheme(int delta);
    void handleThemeKeys();
    void drawThemePicker();
    void saveSettingsNow();
    void wrapEditorSelection(const char* before, const char* after);

    // Modal folder picker. Returns true when a folder was chosen (sets out).
    bool drawFolderPicker(const char* title, std::string& out);

    void saveWindowState();

    Settings m_settings;
    Database m_database;
    Project m_project;
    std::unique_ptr<Storage> m_storage;
    NoteManager m_notes;
    ImageStore m_images;
    ProjectionWindow m_projection;
    InitiativeTracker m_initiative;
    LayoutManager m_layout;

    // Initiative panel input state.
    char m_initiativeName[256] = {0};
    bool m_initiativeDirty = false;

    std::string m_iniPath;   // imgui.ini path (must outlive the pointer)
    bool m_needsDefaultLayout = true;

    // Notes UI state.
    std::string m_selectedPath;
    std::string m_editorBuffer;
    std::string m_loadedPath;
    std::string m_reopenRoot;     // last notes root, for quick re-open after close
    bool m_editorDirty = false;
    bool m_notesEditorOpen = true;   // type window visible in Notes panel
    bool m_notesPreviewOpen = true;  // render view visible in Notes panel
    bool m_clearImageCachePending = false;

    // Editor selection/cursor (byte offsets) + pending wrap application.
    int m_editorSelStart = 0;
    int m_editorSelEnd = 0;
    bool m_wrapPending = false;
    int m_wrapSelStart = 0;
    int m_wrapSelEnd = 0;

    // Pending auto-inserted list marker (applied on the next frame).
    bool m_autoListPending = false;
    int m_autoListSel = 0;

    // Rename / delete modals.
    bool m_renameOpen = false;
    std::string m_renameTarget;
    char m_renameName[256] = {0};

    bool m_deleteOpen = false;
    std::string m_deleteTarget;

    // Unsaved-changes prompt.
    bool m_promptUnsaved = false;
    std::string m_pendingOpen;
    bool m_quitRequested = false;

    // Live-resize autosave.
    int m_savedW = -1;
    int m_savedH = -1;
    double m_lastSettingsSave = 0.0;

    // Folder picker state.
    bool m_pickerOpen = false;
    std::string m_pickerTitle;
    std::string m_pickerCurrent;
    int m_pickerTarget = 0;  // 0 = notes, 1 = images

    // New note dialog state.
    bool m_newNoteOpen = false;
    char m_newNoteName[256] = {0};

    // Theme selector dialog state.
    bool m_themePickerOpen = false;

    // Projection UI state.
    int m_selectedImage = -1;
    int m_projectionMonitor = 0;
    std::shared_ptr<Image> m_showingImage;

    void* m_window = nullptr;  // GLFWwindow*
};

}  // namespace ab