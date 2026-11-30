#include "app/Application.h"

#include "app/Theme.h"
#include "notes/MarkdownRenderer.h"
#include "platform/Platform.h"

#if defined(__ANDROID__)
#include "platform/android/AndroidStorage.h"
#else
#include "platform/desktop/DesktopStorage.h"
#endif

#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_opengl3.h>

#if defined(__ANDROID__)
#include "platform/GL.h"

#include <EGL/egl.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <backends/imgui_impl_android.h>
#include <jni.h>
#else
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <backends/imgui_impl_glfw.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>

namespace ab {

namespace fs = std::filesystem;

#if !defined(__ANDROID__)
static void glfwErrorCallback(int error, const char* description) {
    std::fprintf(stderr, "GLFW error %d: %s\n", error, description);
}
#endif

// After a button is pressed or a field is entered, keep it as the keyboard
// navigation focus so pressing Tab continues from that widget.
static void RetainLastWidgetFocus() {
    if (!ImGui::IsItemActivated()) {
        return;
    }
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ImGui::SetNavID(g.LastItemData.ID, g.NavWindow == g.CurrentWindow
                                           ? g.NavLayer
                                           : ImGuiNavLayer_Main,
                    g.LastItemData.ID, ImRect());
    g.NavWindow = g.CurrentWindow;
    g.NavFocusScopeId = g.LastItemData.ID;
}

// Number of consecutive `c` characters at the start of [from, end).
static int runLen(const std::string& s, int from, int end, char c) {
    int r = 0;
    for (int i = from; i < end && s[i] == c; ++i) {
        ++r;
    }
    return r;
}

// Number of consecutive `c` characters just before `end` (scanning left).
static int runLenBefore(const std::string& s, int end, char c) {
    int r = 0;
    for (int i = end - 1; i >= 0 && s[i] == c; --i) {
        ++r;
    }
    return r;
}

// Builds the next Markdown list-item prefix from a list line. Preserves the
// indentation, increments ordered numbering, and keeps the bullet character.
// Returns false for non-list lines and for empty items (which end the list).
static bool nextListItemPrefix(const std::string& line, std::string& out) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    if (i >= line.size()) {
        return false;
    }
    const std::string indent = line.substr(0, i);

    bool ordered = false;
    char bullet = 0;
    char delim = '.';
    int number = 0;
    size_t markerEnd = i;
    if (line[i] == '-' || line[i] == '*' || line[i] == '+') {
        bullet = line[i];
        markerEnd = i + 1;
    } else if (std::isdigit(static_cast<unsigned char>(line[i]))) {
        ordered = true;
        size_t j = i;
        while (j < line.size() &&
               std::isdigit(static_cast<unsigned char>(line[j]))) {
            ++j;
        }
        if (j >= line.size() || (line[j] != '.' && line[j] != ')')) {
            return false;
        }
        number = std::atoi(line.substr(i, j - i).c_str());
        delim = line[j];
        markerEnd = j + 1;
    } else {
        return false;
    }

    if (markerEnd < line.size() && line[markerEnd] != ' ' &&
        line[markerEnd] != '\t') {
        return false;
    }
    size_t contentStart = markerEnd;
    while (contentStart < line.size() &&
           (line[contentStart] == ' ' || line[contentStart] == '\t')) {
        ++contentStart;
    }
    if (contentStart >= line.size()) {
        return false;  // empty item: pressing Enter ends the list
    }

    std::string task;
    if (line.compare(contentStart, 4, "[ ] ") == 0 ||
        line.compare(contentStart, 4, "[x] ") == 0 ||
        line.compare(contentStart, 4, "[X] ") == 0) {
        task = "[ ] ";
    }

    if (ordered) {
        out = indent + std::to_string(number + 1) + delim + " " + task;
    } else {
        out = indent + std::string(1, bullet) + " " + task;
    }
    return true;
}

#if !defined(__ANDROID__)
static std::string homeDir() {
    return platform::homeDir();
}
#endif

static std::string defaultDbPath() {
    return platform::pathToUtf8(platform::configDir() / "ab.db");
}

static std::string defaultIniPath() {
    return platform::pathToUtf8(platform::configDir() / "imgui.ini");
}

// Index of the monitor containing the center of `window`, or -1.
#if !defined(__ANDROID__)
static int windowMonitorIndex(GLFWwindow* window) {
    if (!window) {
        return -1;
    }
    int wx = 0;
    int wy = 0;
    int ww = 0;
    int wh = 0;
    glfwGetWindowPos(window, &wx, &wy);
    glfwGetWindowSize(window, &ww, &wh);
    const int cx = wx + ww / 2;
    const int cy = wy + wh / 2;

    int count = 0;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    for (int i = 0; i < count; ++i) {
        int mx = 0;
        int my = 0;
        glfwGetMonitorPos(monitors[i], &mx, &my);
        const GLFWvidmode* mode = glfwGetVideoMode(monitors[i]);
        if (!mode) {
            continue;
        }
        if (cx >= mx && cx < mx + mode->width && cy >= my &&
            cy < my + mode->height) {
            return i;
        }
    }
    return -1;
}
#endif

Application::Application() = default;

Application::~Application() = default;

bool Application::init() {
#if defined(__ANDROID__)
    return false;
#else
    if (!initCore()) {
        return false;
    }
    return initGraphics();
#endif
}

bool Application::initCore() {

    // Load settings from DB before creating the window.
    std::error_code dirEc;
    fs::create_directories(platform::configDir(), dirEc);
    if (!m_database.open(defaultDbPath())) {
        std::fprintf(stderr, "Failed to open database: %s\n",
                     m_database.lastError().c_str());
        return false;
    }
    m_database.ensureSchema();
    m_settings.load(m_database);

    m_project.setRootPath(m_settings.lastProjectPath);
    m_reopenRoot = m_settings.lastProjectPath;

#if defined(__ANDROID__)
    m_storage = platform::makeAndroidStorage();
#else
    m_storage = std::make_unique<DesktopStorage>();
#endif
    if (!m_storage) {
        return false;
    }
    m_notes.setStorage(*m_storage);
    m_images.setStorage(*m_storage);
    m_notes.rescan(platform::pathFromUtf8(m_project.rootPath()));
    m_images.rescan(platform::pathFromUtf8(m_settings.lastImagesPath));
    m_initiative.load(m_database);

    // Register dock-able panels for the layout manager.
    m_layout.registerWindow("Notes");
    m_layout.registerWindow("Initiative");
    m_layout.registerWindow("Projection");

    // Default new-note name.
    std::snprintf(m_newNoteName, sizeof(m_newNoteName), "New Note.md");
    return true;
}

#if defined(__ANDROID__)
bool Application::initGraphics() {
    return false;
}
#else
bool Application::initGraphics() {
    glfwSetErrorCallback(glfwErrorCallback);

#if defined(__linux__) && !defined(__ANDROID__)
    // On Wayland, GLFW blocks in the frame-callback during vsync when the
    // window is occluded (e.g. switching desktops on a tiling compositor),
    // which the compositor then reports as "application not responding".
    // Prefer X11/XWayland by default; allow opting back into Wayland via
    // the AB_GLFW_PLATFORM environment variable ("wayland" or "x11").
    {
        const char* platformHint = std::getenv("AB_GLFW_PLATFORM");
        bool useWayland =
            (platformHint && std::strcmp(platformHint, "wayland") == 0);
        if (useWayland) {
            glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WAYLAND);
        } else {
            glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
        }
    }
#endif
    if (!glfwInit()) {
#if defined(__linux__) && !defined(__ANDROID__)
        // If X11 was unavailable, retry with automatic platform selection.
        glfwInitHint(GLFW_PLATFORM, GLFW_ANY_PLATFORM);
#endif
        if (!glfwInit()) {
            return false;
        }
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

    m_window = glfwCreateWindow(m_settings.windowWidth, m_settings.windowHeight,
                                "Adventure Board", nullptr, nullptr);
    if (!m_window) {
        std::fprintf(stderr, "Failed to create GLFW window.\n");
        glfwTerminate();
        return false;
    }

    glfwMakeContextCurrent(static_cast<GLFWwindow*>(m_window));
    glfwSwapInterval(1);  // vsync

    if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
        std::fprintf(stderr, "Failed to initialize OpenGL loader (glad).\n");
        glfwTerminate();
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGuiIO& io = ImGui::GetIO();
    applyTheme(m_settings.theme);
    loadFonts(io);
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable |
                      ImGuiConfigFlags_NavEnableKeyboard;
    m_iniPath = defaultIniPath();
    m_needsDefaultLayout = !fs::exists(platform::pathFromUtf8(m_iniPath));
    io.IniFilename = m_iniPath.c_str();

    // Scale style/font a little larger for readability.
    ImGui::GetStyle().ScaleAllSizes(1.0f);

    ImGui_ImplGlfw_InitForOpenGL(static_cast<GLFWwindow*>(m_window), true);
    ImGui_ImplOpenGL3_Init("#version 330");

    // Default projection target: a monitor other than the one hosting the app
    // (avoid covering the window the user is working in).
    {
        int count = 0;
        glfwGetMonitors(&count);
        if (count > 1) {
            const int mainMon =
                windowMonitorIndex(static_cast<GLFWwindow*>(m_window));
            m_projectionMonitor = mainMon >= 0 ? (mainMon + 1) % count : 1;
        }
    }

    return true;
}
#endif

void Application::saveWindowState() {
#if !defined(__ANDROID__)
    if (m_window) {
        GLFWwindow* window = static_cast<GLFWwindow*>(m_window);
        int w = 0;
        int h = 0;
        glfwGetWindowSize(window, &w, &h);
        if (w > 0 && h > 0) {
            m_settings.windowWidth = w;
            m_settings.windowHeight = h;
        }
    }
#endif
    m_settings.lastProjectPath = m_project.rootPath();
    m_settings.lastImagesPath = platform::pathToUtf8(m_images.root());
    m_settings.save(m_database);
    if (m_initiativeDirty) {
        m_initiative.save(m_database);
    }
}

void Application::shutdown() {
    saveWindowState();
    shutdownGraphics();
    shutdownCore();
}

void Application::shutdownGraphics() {
#if defined(__ANDROID__)
    // Android graphics lifetime is owned by the Android host.
#else
    // Make sure GL resources are torn down in the main context.
    if (m_window) {
        glfwMakeContextCurrent(static_cast<GLFWwindow*>(m_window));
    }
    m_projection.close();
    MarkdownRenderer::clearImageCache();

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    if (m_window) {
        glfwDestroyWindow(static_cast<GLFWwindow*>(m_window));
    }
    glfwTerminate();
#endif
}

void Application::shutdownCore() {
    m_database.close();
}

void Application::openNotesFolder(const fs::path& path) {
    if (path.empty()) {
        return;
    }
    m_project.setRootPath(platform::pathToUtf8(path));
    m_notes.rescan(path);
    m_reopenRoot = platform::pathToUtf8(path);
    m_clearImageCachePending = true;
    m_selectedPath.clear();
    m_editorBuffer.clear();
    m_editorDirty = false;
    m_wrapPending = false;
    m_autoListPending = false;
}

void Application::closeNotesFolder() {
    m_reopenRoot = m_project.rootPath();
    m_project.setRootPath("");
    m_notes.rescan("");
    m_clearImageCachePending = true;
    m_selectedPath.clear();
    m_editorBuffer.clear();
    m_editorDirty = false;
    m_wrapPending = false;
    m_autoListPending = false;
}

void Application::openImagesFolder(const fs::path& path) {
    if (path.empty()) {
        return;
    }
    m_images.rescan(path);
    m_selectedImage = -1;
}

void Application::selectNote(const std::string& relativePath) {
    if (relativePath == m_selectedPath) {
        return;
    }
    m_selectedPath = relativePath;
    if (!m_notes.read(platform::pathFromUtf8(relativePath), m_editorBuffer)) {
        m_editorBuffer.clear();
    }
    m_editorDirty = false;
    m_wrapPending = false;
    m_autoListPending = false;
}

void Application::requestOpenNote(const std::string& relativePath) {
    if (relativePath == m_selectedPath) {
        return;
    }
    if (m_editorDirty) {
        m_promptUnsaved = true;
        m_pendingOpen = relativePath;
        m_quitRequested = false;
        return;
    }
    selectNote(relativePath);
}

void Application::beginRename(const std::string& relativePath) {
    m_renameTarget = relativePath;
    std::snprintf(m_renameName, sizeof(m_renameName), "%s",
                  platform::pathToUtf8(
                      platform::pathFromUtf8(relativePath).filename())
                      .c_str());
    m_renameOpen = true;
}

void Application::doRename() {
    std::string name = m_renameName;
    m_renameOpen = false;
    if (name.empty() ||
        platform::pathFromUtf8(m_renameTarget).filename() ==
            platform::pathFromUtf8(name)) {
        return;
    }
    fs::path parent = platform::pathFromUtf8(m_renameTarget).parent_path();
    fs::path newRel = parent / platform::pathFromUtf8(name);
    if (m_notes.rename(platform::pathFromUtf8(m_renameTarget),
                       newRel)) {
        m_notes.rescan(m_notes.root());
        if (m_selectedPath == m_renameTarget) {
            m_selectedPath = platform::pathToUtf8(newRel);
        }
    }
}

void Application::beginDelete(const std::string& relativePath) {
    m_deleteTarget = relativePath;
    m_deleteOpen = true;
}

void Application::doDelete() {
    m_deleteOpen = false;
    if (m_notes.remove(platform::pathFromUtf8(m_deleteTarget))) {
        m_notes.rescan(m_notes.root());
        if (m_selectedPath == m_deleteTarget) {
            m_selectedPath.clear();
            m_editorBuffer.clear();
            m_editorDirty = false;
        }
    }
}

void Application::requestQuit() {
    if (m_editorDirty) {
        m_promptUnsaved = true;
        m_pendingOpen.clear();
        m_quitRequested = true;
    } else {
#if defined(__ANDROID__)
        // Android lifecycle is owned by the host.
#else
        glfwSetWindowShouldClose(static_cast<GLFWwindow*>(m_window), GLFW_TRUE);
#endif
    }
}

void Application::applySettingsTheme() {
    applyTheme(m_settings.theme);
}

void Application::setTheme(const char* id) {
    m_settings.theme = id;
    applySettingsTheme();
    m_settings.save(m_database);
}

void Application::cycleTheme(int delta) {
    const auto& themes = ab::availableThemes();
    const int n = static_cast<int>(themes.size());
    if (n == 0) {
        return;
    }
    int idx = 0;
    for (int i = 0; i < n; ++i) {
        if (m_settings.theme == themes[i].id) {
            idx = i;
            break;
        }
    }
    idx = (idx + delta + n) % n;
    setTheme(themes[idx].id);
}

void Application::handleThemeKeys() {
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) ||
        io.WantTextInput) {
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_RightBracket, false)) {
        cycleTheme(+1);
    } else if (ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false)) {
        cycleTheme(-1);
    }
}

void Application::drawThemePicker() {
    if (!m_themePickerOpen) {
        return;
    }
    ImGui::OpenPopup("Theme");
    if (ImGui::BeginPopupModal("Theme", &m_themePickerOpen,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        bool groupLight = false;
        for (const auto& t : ab::availableThemes()) {
            if (t.isLight != groupLight) {
                groupLight = t.isLight;
                ImGui::SeparatorText(groupLight ? "Light" : "Dark");
            }
            if (ImGui::Selectable(t.label, m_settings.theme == t.id)) {
                setTheme(t.id);
                m_themePickerOpen = false;
            }
        }
        ImGui::EndPopup();
    }
}

void Application::wrapEditorSelection(const char* before, const char* after) {
    int s = std::min(m_editorSelStart, m_editorSelEnd);
    int e = std::max(m_editorSelStart, m_editorSelEnd);
    const int n = static_cast<int>(m_editorBuffer.size());
    s = std::clamp(s, 0, n);
    e = std::clamp(e, 0, n);

    // No selection: wrap the word under the cursor instead.
    if (s == e) {
        auto isWord = [](char c) {
            return !(c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                     c == '*' || c == '_' || c == '~' || c == '`' ||
                     c == '#' || c == '|' || c == '[' || c == ']' ||
                     c == '<' || c == '>' || c == '(' || c == ')' ||
                     c == '.' || c == ',' || c == ';' || c == ':' ||
                     c == '!' || c == '?' || c == '"' || c == '\'');
        };
        int wl = e;
        int wr = e;
        while (wl > 0 && isWord(m_editorBuffer[wl - 1])) {
            --wl;
        }
        while (wr < n && isWord(m_editorBuffer[wr])) {
            ++wr;
        }
        if (wl == wr) {
            return;  // cursor not inside a word
        }
        s = wl;
        e = wr;
    }

    const int bl = static_cast<int>(std::strlen(before));
    const int al = static_cast<int>(std::strlen(after));
    std::string sel = m_editorBuffer.substr(s, e - s);
    bool multiline = sel.find('\n') != std::string::npos;

    auto isWrappedLine = [&](const std::string& line) {
        return line.size() >= static_cast<size_t>(bl + al) &&
               line.compare(0, bl, before) == 0 &&
               line.compare(line.size() - al, al, after) == 0;
    };
    auto innerOf = [&](const std::string& line) {
        return line.substr(bl, line.size() - bl - al);
    };

    // Decide whether this invocation should *unwrap* (markers already
    // present) instead of adding more.
    bool unwrap = false;
    bool caseA = false;
    bool caseB = false;
    if (multiline) {
        // Unwrap only if every non-empty line is already wrapped.
        bool anyContent = false;
        bool allWrapped = true;
        size_t pos = 0;
        while (pos <= sel.size()) {
            size_t nl = sel.find('\n', pos);
            std::string line =
                sel.substr(pos, (nl == std::string::npos ? sel.size() : nl) - pos);
            if (!line.empty()) {
                anyContent = true;
                if (!isWrappedLine(line)) {
                    allWrapped = false;
                    break;
                }
            }
            if (nl == std::string::npos) {
                break;
            }
            pos = nl + 1;
        }
        unwrap = anyContent && allWrapped;
    } else {
        // Case A: selection includes the markers (e.g. selected **text**).
        // But only when the marker runs are exactly `before`/`after` long,
        // otherwise "**word**" selected would be treated as single "*"
        // markers for the italic button.
        caseA =
            sel.size() >= static_cast<size_t>(bl + al) &&
            sel.compare(0, bl, before) == 0 &&
            sel.compare(sel.size() - al, al, after) == 0 &&
            runLen(sel, 0, bl, before[0]) == bl &&
            runLenBefore(sel, static_cast<int>(sel.size()), after[0]) == al;
        // Case B: markers flank the selection (e.g. word **selected**, no **).
        caseB =
            s >= bl && e + al <= n &&
            m_editorBuffer.compare(s - bl, bl, before) == 0 &&
            m_editorBuffer.compare(e, al, after) == 0 &&
            runLenBefore(m_editorBuffer, s, before[0]) == bl &&
            runLen(m_editorBuffer, e, e + al, after[0]) == al;
        unwrap = caseA || caseB;
    }

    // Build the replacement text and the new selection range.
    int st = s;                      // start of the region to replace
    int ln = e - s;                  // length of that region
    std::string rep;
    int selS = s;
    int selE = s;

    if (multiline) {
        size_t pos = 0;
        while (pos <= sel.size()) {
            size_t nl = sel.find('\n', pos);
            std::string line =
                sel.substr(pos, (nl == std::string::npos ? sel.size() : nl) - pos);
            if (line.empty()) {
                rep += line;
            } else if (unwrap && isWrappedLine(line)) {
                rep += innerOf(line);
            } else if (unwrap) {
                rep += line;
            } else {
                rep += std::string(before) + line + std::string(after);
            }
            if (nl == std::string::npos) {
                break;
            }
            rep += '\n';
            pos = nl + 1;
        }
        selS = s;
        selE = s + static_cast<int>(rep.size());
    } else if (unwrap) {
        if (caseA) {
            // Case A: strip markers that are inside the selection.
            rep = innerOf(sel);
            selS = s + bl;
            selE = selS + static_cast<int>(rep.size());
        } else {
            // Case B: remove the flanking markers around the selection.
            st = s - bl;
            ln = (e + al) - (s - bl);
            rep = sel;
            selS = st;
            selE = selS + static_cast<int>(rep.size());
        }
    } else {
        rep = std::string(before) + sel + std::string(after);
        selS = s + bl;
        selE = selS + static_cast<int>(sel.size());
    }

    m_editorBuffer.replace(st, ln, rep);
    m_editorDirty = true;
    m_wrapSelStart = selS;
    m_wrapSelEnd = selE;
    m_wrapPending = true;
}

void Application::saveSettingsNow() {
#if defined(__ANDROID__)
    int w = m_settings.windowWidth;
    int h = m_settings.windowHeight;
#else
    GLFWwindow* window = static_cast<GLFWwindow*>(m_window);
    int w = 0;
    int h = 0;
    glfwGetWindowSize(window, &w, &h);
    m_settings.windowWidth = w;
    m_settings.windowHeight = h;
#endif
    m_settings.lastProjectPath = m_project.rootPath();
    m_settings.lastImagesPath = platform::pathToUtf8(m_images.root());
    m_settings.save(m_database);
    m_savedW = w;
    m_savedH = h;
}

void Application::requestNotesFolder() {
#if defined(__ANDROID__)
    platform::androidRequestFolderPick(0);
#else
    m_pickerTitle = "Choose notes folder";
    m_pickerTarget = 0;
    m_pickerCurrent = m_project.rootPath().empty()
                          ? (m_reopenRoot.empty() ? homeDir() : m_reopenRoot)
                          : m_project.rootPath();
    m_pickerOpen = true;
#endif
}

void Application::requestImagesFolder() {
#if defined(__ANDROID__)
    platform::androidRequestFolderPick(1);
#else
    m_pickerTitle = "Choose images folder";
    m_pickerTarget = 1;
    m_pickerCurrent = m_images.root().empty()
                          ? homeDir()
                          : platform::pathToUtf8(m_images.root());
    m_pickerOpen = true;
#endif
}

void Application::createNewNote() {
    if (!m_notes.hasRoot()) {
        // No folder yet; guide the user to pick one first.
        m_newNoteOpen = false;
        requestNotesFolder();
        return;
    }
    std::string name = m_newNoteName;
    if (name.empty()) {
        name = "New Note.md";
    } else if (platform::pathFromUtf8(name).extension() != ".md") {
        name += ".md";
    }
    if (m_notes.create(platform::pathFromUtf8(name))) {
        m_notes.rescan(m_notes.root());
        selectNote(name);
    }
}

// Recursively renders the note tree. Directories are collapsible nodes,
// files are clickable leaf entries; both support a right-click context menu.
static void drawTree(const fs::path& dir, NoteManager& notes,
                     const std::string& selected,
                     const std::function<void(const std::string&)>& onSelect,
                     const std::function<void(const std::string&)>& onRename,
                     const std::function<void(const std::string&)>& onDelete) {
    std::vector<NoteManager::Entry> entries;
    for (const auto& e : notes.entries(dir)) {
        if (e.path.parent_path() == dir) {
            entries.push_back(e);
        }
    }

    for (const auto& e : entries) {
        std::string label = platform::pathToUtf8(e.path.filename());
        std::string rel = platform::pathToUtf8(e.path);

        ImGui::PushID(rel.c_str());

        if (e.isDir) {
            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow |
                                       ImGuiTreeNodeFlags_SpanAvailWidth;
            bool opened = ImGui::TreeNodeEx("%s/", flags, "%s", label.c_str());
            if (opened) {
                drawTree(e.path, notes, selected, onSelect, onRename, onDelete);
                ImGui::TreePop();
            }
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem("Rename")) {
                    onRename(rel);
                }
                ImGui::EndPopup();
            }
        } else {
            bool isSelected = (selected == rel);
            if (ImGui::Selectable(label.c_str(), isSelected)) {
                onSelect(rel);
            }
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem("Rename")) {
                    onRename(rel);
                }
                if (ImGui::MenuItem("Delete")) {
                    onDelete(rel);
                }
                ImGui::EndPopup();
            }
        }

        ImGui::PopID();
    }
}

void Application::drawMenuBar() {
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("New note", "Ctrl+N")) {
                m_newNoteOpen = true;
            }
            if (ImGui::MenuItem("Open notes folder...")) {
                requestNotesFolder();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Quit")) {
                requestQuit();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View")) {
            if (ImGui::MenuItem("Theme...")) {
                m_themePickerOpen = true;
            }
            ImGui::Separator();
            if (ImGui::BeginMenu("Layout")) {
                const ImVec2 workSize = ImGui::GetMainViewport()->WorkSize;
                if (ImGui::MenuItem("Reset layout", "r")) {
                    m_layout.applyDefaultLayout(ImGui::GetID("MainDockSpace"),
                                                workSize);
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Notes", nullptr, m_layout.isWindowOpen("Notes"))) {
                    m_layout.setWindowOpen("Notes", !m_layout.isWindowOpen("Notes"));
                }
                if (ImGui::MenuItem("Initiative", nullptr, m_layout.isWindowOpen("Initiative"))) {
                    m_layout.setWindowOpen("Initiative", !m_layout.isWindowOpen("Initiative"));
                }
                if (ImGui::MenuItem("Projection", nullptr, m_layout.isWindowOpen("Projection"))) {
                    m_layout.setWindowOpen("Projection", !m_layout.isWindowOpen("Projection"));
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }
}

void Application::drawNotesPanel() {
    ImGui::Begin("Notes");

    // Toolbar: folder + actions.
    ImGui::TextDisabled("Folder: %s",
                        m_project.rootPath().empty() ? "(none)"
                                                     : m_project.rootPath().c_str());
    if (ImGui::Button("Open folder...")) {
        requestNotesFolder();
    }
    if (m_notes.hasRoot()) {
        ImGui::SameLine();
        if (ImGui::Button("Close folder")) {
            closeNotesFolder();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("New note")) {
        m_newNoteOpen = true;
    }
    ImGui::SameLine();
    bool canSave = !m_selectedPath.empty();
    if (!canSave) {
        ImGui::BeginDisabled();
    }
    if (ImGui::Button("Save")) {
        if (m_notes.write(platform::pathFromUtf8(m_selectedPath),
                      m_editorBuffer)) {
            m_editorDirty = false;
        }
    }
    if (!canSave) {
        ImGui::EndDisabled();
    }
    if (m_editorDirty) {
        ImGui::SameLine();
        ImGui::TextColored(ab::warningColor(), "*");
    }

    // Markdown formatting for the selected text / word under the cursor.
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    if (ImGui::Button("B")) {
        wrapEditorSelection("**", "**");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Bold (**text**)");
    }
    ImGui::SameLine();
    if (ImGui::Button("I")) {
        wrapEditorSelection("*", "*");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Italic (*text*)");
    }
    ImGui::SameLine();
    if (ImGui::Button("U")) {
        wrapEditorSelection("__", "__");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Underline (__text__)");
    }
    ImGui::SameLine();
    if (ImGui::Button("S")) {
        wrapEditorSelection("~~", "~~");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Strikethrough (~~text~~)");
    }
    ImGui::SameLine();
    if (ImGui::Button("<>")) {
        wrapEditorSelection("`", "`");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Inline code (`text`)");
    }

    // Type / Render view toggles (close and reopen the sub-panels).
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    if (ImGui::Checkbox("Type", &m_notesEditorOpen)) {
        if (!m_notesEditorOpen) {
            ImGui::ClearActiveID();  // drop focus from the (now hidden) editor
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Show/hide the text editor");
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Render", &m_notesPreviewOpen)) {
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Show/hide the rendered markdown view");
    }

    ImGui::Separator();

    // Left: tree.
    ImGui::BeginChild("notes_tree", ImVec2(240, 0), ImGuiChildFlags_Borders);
    if (m_notes.hasRoot()) {
        drawTree(fs::path(), m_notes, m_selectedPath,
                 [this](const std::string& p) { requestOpenNote(p); },
                 [this](const std::string& p) { beginRename(p); },
                 [this](const std::string& p) { beginDelete(p); });
    } else {
        ImGui::TextDisabled("Open a notes folder to begin.");
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // Right: editor + preview.
    ImGui::BeginChild("notes_content", ImVec2(0, 0), ImGuiChildFlags_Borders);

    if (m_selectedPath.empty()) {
        ImGui::TextDisabled("Select or create a note.");
        ImGui::EndChild();
        ImGui::End();
        return;
    }

    float availH = ImGui::GetContentRegionAvail().y;
    float editorH = 0.0f;
    float previewH = 0.0f;
    if (m_notesEditorOpen && m_notesPreviewOpen) {
        editorH = availH * 0.5f;
        previewH = availH - editorH;
    } else if (m_notesEditorOpen) {
        editorH = availH;
    } else if (m_notesPreviewOpen) {
        previewH = availH;
    }

    if (m_notesEditorOpen) {
        ImGui::BeginChild("editor", ImVec2(0, editorH), ImGuiChildFlags_Borders);
        const ImGuiID srcId = ImGui::GetID("##src");

        // Apply a pending formatting wrap or auto-inserted list marker:
        // re-sync ImGui's internal buffer with the edited text and hand focus
        // back to the editor.
        if (m_wrapPending || m_autoListPending) {
            if (ImGuiInputTextState* st = ImGui::GetInputTextState(srcId)) {
                st->ReloadUserBufAndKeepSelection();
            }
            ImGui::SetKeyboardFocusHere(0);
        }

        // Detect Enter before InputText handles it; used to continue lists.
        bool enterPressed = false;
        if (!m_wrapPending && !m_autoListPending) {
            const ImGuiIO& io = ImGui::GetIO();
            if (ImGui::GetInputTextState(srcId)) {
                enterPressed =
                    !io.KeyShift && !io.KeyCtrl && !io.KeyAlt &&
                    (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                     ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
            }
        }

        size_t cap = m_editorBuffer.size() + 1024;
        if (cap < 4096) {
            cap = 4096;
        }
        m_editorBuffer.resize(cap);
        if (ImGui::InputTextMultiline("##src", m_editorBuffer.data(),
                                      m_editorBuffer.size(),
                                      ImVec2(-1, -1),
                                      ImGuiInputTextFlags_AllowTabInput)) {
            m_editorDirty = true;
        }
        m_editorBuffer.resize(std::strlen(m_editorBuffer.c_str()));

        // Track selection/cursor for the next formatting operation, and restore
        // the pending selection after a wrap or list continuation.
        if (ImGuiInputTextState* st = ImGui::GetInputTextState(srcId)) {
            m_editorSelStart = st->GetSelectionStart();
            m_editorSelEnd = st->GetSelectionEnd();
            if (m_wrapPending) {
                st->SetSelection(m_wrapSelStart, m_wrapSelEnd);
                // Keep the cached range in sync with what was applied, otherwise
                // the next formatting button acts on stale (pre-wrap) offsets.
                m_editorSelStart = m_wrapSelStart;
                m_editorSelEnd = m_wrapSelEnd;
                m_wrapPending = false;
            } else if (m_autoListPending) {
                st->SetSelection(m_autoListSel, m_autoListSel);
                m_editorSelStart = m_autoListSel;
                m_editorSelEnd = m_autoListSel;
                m_autoListPending = false;
            }
        } else {
            m_editorSelStart = (m_wrapPending) ? m_wrapSelStart : -1;
            m_editorSelEnd = (m_wrapPending) ? m_wrapSelEnd : -1;
            if (m_wrapPending) {
                m_wrapPending = false;
            }
            m_autoListPending = false;
        }

        // Auto-continue Markdown lists: pressing Enter after a "1. item" or
        // "- item" line inserts the next marker, preserving indentation and
        // incrementing ordered numbering.
        if (enterPressed) {
            if (ImGuiInputTextState* st = ImGui::GetInputTextState(srcId)) {
                const int cursor = st->GetCursorPos();
                if (cursor > 0 && cursor <= static_cast<int>(m_editorBuffer.size()) &&
                    m_editorBuffer[cursor - 1] == '\n') {
                    const int lineEnd = cursor - 1;
                    int lineStart = lineEnd;
                    while (lineStart > 0 &&
                           m_editorBuffer[lineStart - 1] != '\n') {
                        --lineStart;
                    }
                    const std::string prevLine =
                        m_editorBuffer.substr(lineStart, lineEnd - lineStart);
                    std::string prefix;
                    if (nextListItemPrefix(prevLine, prefix)) {
                        m_editorBuffer.insert(static_cast<size_t>(cursor),
                                              prefix);
                        m_autoListPending = true;
                        m_autoListSel =
                            cursor + static_cast<int>(prefix.size());
                        m_editorDirty = true;
                    }
                }
            }
        }
        ImGui::EndChild();
    }

    if (m_notesPreviewOpen) {
        ImGui::BeginChild("preview", ImVec2(0, previewH), ImGuiChildFlags_Borders);
        MarkdownRenderer::render(
            m_editorBuffer,
            m_notes.absolute(
                platform::pathFromUtf8(m_selectedPath).parent_path()),
            *m_storage);
        ImGui::EndChild();
    }

    if (!m_notesEditorOpen && !m_notesPreviewOpen) {
        ImGui::TextDisabled("Use the 'Type' and 'Render' toggles above to open a view.");
    }

    ImGui::EndChild();
    ImGui::End();
}

void Application::drawProjectionPanel() {
    ImGui::Begin("Projection");

    // Images folder.
    const std::string imagesRoot = platform::pathToUtf8(m_images.root());
    ImGui::TextDisabled("Folder: %s",
                        m_images.root().empty() ? "(none)"
                                                : imagesRoot.c_str());
    if (ImGui::Button("Open folder...")) {
        requestImagesFolder();
    }
    ImGui::SameLine();
    if (ImGui::Button("Rescan")) {
        m_images.rescan(m_images.root());
        m_selectedImage = -1;
    }

    // Monitor + open/close + blackout.
#if defined(__ANDROID__)
    ImGui::TextDisabled(
        "Uses the first available external presentation display.");
#else
    int monitorCount = 0;
    GLFWmonitor** monitors = glfwGetMonitors(&monitorCount);
    ImGui::Text("Monitor:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200);
    std::string monitorLabel = std::to_string(m_projectionMonitor);
    if (m_projectionMonitor >= 0 && m_projectionMonitor < monitorCount) {
        if (const char* n = glfwGetMonitorName(monitors[m_projectionMonitor])) {
            monitorLabel += " - ";
            monitorLabel += n;
        }
    }
    if (ImGui::BeginCombo("##monitor", monitorLabel.c_str())) {
        for (int i = 0; i < monitorCount; ++i) {
            std::string name = std::to_string(i);
            if (glfwGetMonitorName(monitors[i])) {
                name += " - ";
                name += glfwGetMonitorName(monitors[i]);
            }
            if (ImGui::Selectable(name.c_str(), i == m_projectionMonitor)) {
                m_projectionMonitor = i;
            }
        }
        ImGui::EndCombo();
    }
#endif

    ImGui::SameLine();
    if (m_projection.isOpen()) {
        if (ImGui::Button("Close projection")) {
            m_projection.close();
        }
    } else {
        if (ImGui::Button("Open projection")) {
            m_projection.open(m_projectionMonitor);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Fullscreen on the selected monitor. Press Esc there to close.");
        }
    }

    ImGui::SameLine();
    bool blackout = m_projection.blackout();
    if (ImGui::Checkbox("Blackout", &blackout)) {
        m_projection.setBlackout(blackout);
    }

    // Presentation controls apply only to the currently projected image.
    if (m_projection.hasImage()) {
        ImGui::SameLine();
        if (ImGui::Button("Rotate L")) {
            m_projection.rotateImage(-1);
        }
        ImGui::SameLine();
        if (ImGui::Button("Rotate R")) {
            m_projection.rotateImage(+1);
        }
        ImGui::SameLine();
        const bool mirrorH = m_projection.mirroredH();
        if (mirrorH) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
        }
        if (ImGui::Button("Mirror H")) {
            m_projection.toggleMirrorH();
        }
        if (mirrorH) {
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        const bool mirrorV = m_projection.mirroredV();
        if (mirrorV) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
        }
        if (ImGui::Button("Mirror V")) {
            m_projection.toggleMirrorV();
        }
        if (mirrorV) {
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset")) {
            m_projection.resetImageTransform();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%d°", m_projection.imageRotation() * 90);
    }

    ImGui::Separator();

    // Gallery.
    const auto& images = m_images.images();
    ImGui::BeginChild("gallery", ImVec2(0, -56), ImGuiChildFlags_Borders);
    if (images.empty()) {
        ImGui::TextDisabled("Open an images folder to browse.");
    }

    const float thumb = 120.0f;
    const float cell = thumb + 16.0f;
    float availW = ImGui::GetContentRegionAvail().x;
    int cols = std::max(1, static_cast<int>(availW / cell));

    int idx = 0;
    const int count = static_cast<int>(images.size());
    while (idx < count) {
        for (int c = 0; c < cols && idx < count; ++c, ++idx) {
            const fs::path& p = images[idx];
            std::string label = platform::pathToUtf8(p.filename());

            ImGui::PushID(idx);
            bool sel = (idx == m_selectedImage);
            if (sel) {
                ImGui::PushStyleColor(ImGuiCol_Button,
                                      ImGui::GetStyle().Colors[ImGuiCol_ButtonActive]);
            }
            if (ImGui::Button(label.c_str(), ImVec2(thumb, thumb))) {
                m_selectedImage = idx;
            }
            if (sel) {
                ImGui::PopStyleColor();
            }
            ImGui::PopID();

            if (c + 1 < cols && idx + 1 < count) {
                ImGui::SameLine();
            }
        }
    }
    ImGui::EndChild();

    // Selected image controls.
    if (m_selectedImage >= 0 && m_selectedImage < static_cast<int>(images.size())) {
        const std::string selectedName =
            platform::pathToUtf8(images[m_selectedImage].filename());
        ImGui::TextUnformatted(selectedName.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Project")) {
            m_showingImage = m_images.load(images[m_selectedImage]);
            m_projection.showImage(m_showingImage);
        }
        ImGui::SameLine();
        if (ImGui::Button("Clear")) {
            m_showingImage.reset();
            m_projection.clearImage();
        }
    }

    ImGui::End();
}

void Application::drawInitiativePanel() {
    ImGui::Begin("Initiative");

    // Add row.
    ImGui::SetNextItemWidth(200);
    ImGui::InputText("Name", m_initiativeName, sizeof(m_initiativeName));
    RetainLastWidgetFocus();
    ImGui::SameLine();
    static int newInit = 0;
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("Init", &newInit);
    RetainLastWidgetFocus();
    ImGui::SameLine();
    if (ImGui::Button("Add")) {
        std::string name = m_initiativeName[0] ? m_initiativeName : "Combatant";
        m_initiative.addParticipant(name);
        m_initiative.participants().back().initiative = newInit;
        m_initiativeName[0] = '\0';
        m_initiativeDirty = true;
    }
    RetainLastWidgetFocus();

    ImGui::Separator();

    // Turn controls.
    if (ImGui::Button("Previous")) {
        m_initiative.previousTurn();
    }
    RetainLastWidgetFocus();
    ImGui::SameLine();
    int round = m_initiative.round();
    ImGui::SetNextItemWidth(90);
    if (ImGui::InputInt("Round", &round)) {
        m_initiative.setRound(round);
        m_initiativeDirty = true;
    }
    RetainLastWidgetFocus();
    ImGui::SameLine();
    if (ImGui::Button("Next turn")) {
        m_initiative.nextTurn();
    }
    RetainLastWidgetFocus();
    ImGui::SameLine();
    if (ImGui::Button("Sort by init")) {
        m_initiative.sortByInitiative();
        m_initiativeDirty = true;
    }
    RetainLastWidgetFocus();
    ImGui::SameLine();
    if (ImGui::Button("Roll all d20")) {
        static std::mt19937 rng(std::random_device{}());
        std::uniform_int_distribution<int> d20(1, 20);
        for (auto& p : m_initiative.participants()) {
            p.initiative = d20(rng);
        }
        m_initiative.sortByInitiative();
        m_initiativeDirty = true;
    }
    RetainLastWidgetFocus();
    ImGui::SameLine();
    if (ImGui::Button("Clear all")) {
        m_initiative.participants().clear();
        m_initiative.restartRound();
        m_initiative.setRound(1);
        m_initiativeDirty = true;
    }
    RetainLastWidgetFocus();

    ImGui::Separator();

    auto& parts = m_initiative.participants();
    if (parts.empty()) {
        ImGui::TextDisabled("No combatants. Add one above.");
        ImGui::End();
        return;
    }

    static const ImGuiTableFlags flags =
        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY |
        ImGuiTableFlags_Resizable;
    if (ImGui::BeginTable("init_table", 6, flags)) {
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 28);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Init", ImGuiTableColumnFlags_WidthFixed, 90);
        ImGui::TableSetupColumn("HP", ImGuiTableColumnFlags_WidthFixed, 200);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 30);
        ImGui::TableHeadersRow();

        int removeId = -1;
        for (size_t i = 0; i < parts.size(); ++i) {
            Participant& p = parts[i];
            ImGui::PushID(p.id);
            ImGui::TableNextRow();

            if (m_initiative.isCurrent(i)) {
                ImVec4 currColor = ab::accentColor();
                currColor.w = 0.55f;
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                       ImGui::GetColorU32(currColor));
            }

            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%d", static_cast<int>(i) + 1);

            ImGui::TableSetColumnIndex(1);
            ImGui::SetNextItemWidth(-1);
            char nameBuf[256];
            std::snprintf(nameBuf, sizeof(nameBuf), "%s", p.name.c_str());
            if (ImGui::InputText("##name", nameBuf, sizeof(nameBuf))) {
                p.name = nameBuf;
                m_initiativeDirty = true;
            }
            RetainLastWidgetFocus();

            ImGui::TableSetColumnIndex(2);
            ImGui::SetNextItemWidth(-1);
            int init = p.initiative;
            if (ImGui::InputInt("##init", &init)) {
                p.initiative = init;
                m_initiativeDirty = true;
            }
            RetainLastWidgetFocus();

            ImGui::TableSetColumnIndex(3);
            float hpW = (ImGui::GetColumnWidth() - 12.0f) * 0.5f;
            if (hpW < 40.0f) {
                hpW = 40.0f;
            }
            ImGui::SetNextItemWidth(hpW);
            int hp = p.hp;
            if (ImGui::InputInt("##hp", &hp)) {
                m_initiative.adjustHp(static_cast<int>(i), hp - p.hp);
                m_initiativeDirty = true;
            }
            RetainLastWidgetFocus();
            ImGui::SameLine(0, 2);
            ImGui::Text("/");
            ImGui::SameLine(0, 2);
            ImGui::SetNextItemWidth(hpW);
            int maxHp = p.maxHp;
            if (ImGui::InputInt("##maxhp", &maxHp)) {
                m_initiative.setMaxHp(static_cast<int>(i), maxHp);
                m_initiativeDirty = true;
            }
            RetainLastWidgetFocus();

            ImGui::TableSetColumnIndex(4);
            ImGui::SetNextItemWidth(-1);
            char statusBuf[256];
            std::snprintf(statusBuf, sizeof(statusBuf), "%s", p.status.c_str());
            if (ImGui::InputText("##status", statusBuf, sizeof(statusBuf))) {
                p.status = statusBuf;
                m_initiativeDirty = true;
            }
            RetainLastWidgetFocus();

            ImGui::TableSetColumnIndex(5);
            if (ImGui::SmallButton("X")) {
                removeId = p.id;
            }
            RetainLastWidgetFocus();

            ImGui::PopID();
        }
        ImGui::EndTable();

        if (removeId >= 0) {
            m_initiative.removeParticipant(removeId);
            m_initiativeDirty = true;
        }
    }

    ImGui::End();
}

bool Application::drawFolderPicker(const char* title, std::string& out) {
    if (!m_pickerOpen) {
        return false;
    }
    bool chosen = false;

    ImGui::OpenPopup(title);
    if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(m_pickerCurrent.c_str());
        ImGui::Separator();

        fs::path cur = platform::pathFromUtf8(m_pickerCurrent);
        if (cur.has_parent_path() && cur != cur.root_path()) {
            if (ImGui::Selectable("  ..")) {
                m_pickerCurrent = platform::pathToUtf8(cur.parent_path());
            }
        }

        const std::vector<fs::path> roots = platform::rootLocations();
        std::vector<fs::path> dirs;
        std::error_code ec;
        for (auto it = fs::directory_iterator(cur, ec);
             it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            bool isDir = it->is_directory(ec);
            if (ec) {
                ec.clear();
                continue;
            }
            if (isDir) {
                dirs.push_back(it->path());
            }
        }
        std::sort(dirs.begin(), dirs.end());

        if (ImGui::BeginChild("picker_dirs", ImVec2(420, 320), true)) {
            if (!roots.empty()) {
                for (const auto& root : roots) {
                    const std::string label =
                        "  " + platform::pathToUtf8(root);
                    if (ImGui::Selectable(label.c_str())) {
                        m_pickerCurrent = platform::pathToUtf8(root);
                    }
                }
                ImGui::Separator();
            }
            for (const auto& d : dirs) {
                std::string label =
                    "  " + platform::pathToUtf8(d.filename());
                if (ImGui::Selectable(label.c_str())) {
                    m_pickerCurrent = platform::pathToUtf8(d);
                }
            }
        }
        ImGui::EndChild();

        ImGui::Separator();
        if (ImGui::Button("Select this folder")) {
            out = m_pickerCurrent;
            chosen = true;
            m_pickerOpen = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            m_pickerOpen = false;
        }

        ImGui::EndPopup();
    }

    return chosen;
}

void Application::draw() {
    if (m_clearImageCachePending) {
        MarkdownRenderer::clearImageCache();
        m_clearImageCachePending = false;
    }

    // Host window covering the *work* area only, so content stays clear of
    // the OS navbar / taskbar and doesn't render underneath it.
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::SetNextWindowViewport(viewport->ID);

    ImGuiWindowFlags hostFlags =
        ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoBackground;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("##HostWindow", nullptr, hostFlags);
    ImGui::PopStyleVar(3);

    ImGuiID dockId = ImGui::GetID("MainDockSpace");
    ImGui::DockSpace(dockId, ImVec2(0, 0), ImGuiDockNodeFlags_PassthruCentralNode);

    // One-time default docking layout on first launch.
    if (m_needsDefaultLayout) {
        m_needsDefaultLayout = false;
        m_layout.applyDefaultLayout(dockId, viewport->WorkSize);
    }

    // Execute keyboard-queued layout commands before the panels are drawn.
    m_layout.applyPending(dockId, viewport->WorkSize);

    // Guarantee no layout exceeds the app screen.
    m_layout.enforceBounds(dockId, viewport->WorkPos, viewport->WorkSize);

    drawMenuBar();
    if (m_layout.isWindowOpen("Notes")) {
        drawNotesPanel();
    }
    if (m_layout.isWindowOpen("Projection")) {
        drawProjectionPanel();
    }
    if (m_layout.isWindowOpen("Initiative")) {
        drawInitiativePanel();
    }

    // Folder picker modal.
    std::string picked;
    if (m_pickerOpen) {
        if (drawFolderPicker(m_pickerTitle.c_str(), picked)) {
            if (m_pickerTarget == 0) {
                openNotesFolder(picked);
            } else {
                openImagesFolder(picked);
            }
        }
    }

    // New-note dialog.
    if (m_newNoteOpen) {
        ImGui::OpenPopup("New note");
        if (ImGui::BeginPopupModal("New note", &m_newNoteOpen,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::InputText("Filename", m_newNoteName, sizeof(m_newNoteName));
            if (ImGui::Button("Create")) {
                createNewNote();
                m_newNoteOpen = false;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                m_newNoteOpen = false;
            }
            ImGui::EndPopup();
        }
    }

    // Rename dialog.
    if (m_renameOpen) {
        ImGui::OpenPopup("Rename");
        if (ImGui::BeginPopupModal("Rename", &m_renameOpen,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::InputText("New name", m_renameName, sizeof(m_renameName));
            if (ImGui::Button("Rename")) {
                doRename();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                m_renameOpen = false;
            }
            ImGui::EndPopup();
        }
    }

    // Delete confirmation dialog.
    if (m_deleteOpen) {
        ImGui::OpenPopup("Delete note");
        if (ImGui::BeginPopupModal("Delete note", &m_deleteOpen,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Delete \"%s\"?",
                        platform::pathToUtf8(
                            platform::pathFromUtf8(m_deleteTarget).filename())
                            .c_str());
            if (ImGui::Button("Delete")) {
                doDelete();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                m_deleteOpen = false;
            }
            ImGui::EndPopup();
        }
    }

    // Theme selector dialog.
    drawThemePicker();

    // Unsaved-changes prompt (switch note or quit).
    if (m_promptUnsaved) {
        ImGui::OpenPopup("Unsaved changes");
        if (ImGui::BeginPopupModal("Unsaved changes", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Save changes to \"%s\"?",
                        platform::pathToUtf8(
                            platform::pathFromUtf8(m_selectedPath).filename())
                            .c_str());
            if (ImGui::Button("Save")) {
                m_notes.write(platform::pathFromUtf8(m_selectedPath),
                      m_editorBuffer);
                m_editorDirty = false;
                m_promptUnsaved = false;
                if (m_quitRequested) {
#if defined(__ANDROID__)
                    // Android lifecycle is owned by the host.
#else
                    glfwSetWindowShouldClose(
                        static_cast<GLFWwindow*>(m_window), GLFW_TRUE);
#endif
                } else if (!m_pendingOpen.empty()) {
                    selectNote(m_pendingOpen);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Discard")) {
                m_editorDirty = false;
                m_promptUnsaved = false;
                if (m_quitRequested) {
#if defined(__ANDROID__)
                    // Android lifecycle is owned by the host.
#else
                    glfwSetWindowShouldClose(
                        static_cast<GLFWwindow*>(m_window), GLFW_TRUE);
#endif
                } else if (!m_pendingOpen.empty()) {
                    selectNote(m_pendingOpen);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                m_promptUnsaved = false;
                m_pendingOpen.clear();
                m_quitRequested = false;
            }
            ImGui::EndPopup();
        }
    }

    // Keyboard layout commands + keymap overlay.
    ImGuiViewport* vp = ImGui::GetMainViewport();
    m_layout.handleKeys(dockId, vp->WorkSize);
    m_layout.renderOverlay();
    handleThemeKeys();

    // Esc also closes the projection from the main window (e.g. when it is on
    // another monitor). Guarded so it doesn't fight menus or text fields.
    if (m_projection.isOpen() &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
        !ImGui::GetIO().WantTextInput &&
        ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        m_projection.close();
#if !defined(__ANDROID__)
        glfwFocusWindow(static_cast<GLFWwindow*>(m_window));
#endif
    }

    ImGui::End();  // ##HostWindow
}

#if !defined(__ANDROID__)
void Application::newFrame() {
    glfwPollEvents();

    // Projection window (when open) leaves its own context current on the
    // previous frame; restore the main window's context for ImGui.
    glfwMakeContextCurrent(static_cast<GLFWwindow*>(m_window));

    // Esc / window-close on the projection is handled there via a callback.
    if (m_projection.isOpen() && m_projection.closeRequested()) {
        m_projection.close();
        glfwFocusWindow(static_cast<GLFWwindow*>(m_window));
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

    draw();

    ImGui::Render();

    GLFWwindow* window = static_cast<GLFWwindow*>(m_window);
    int displayW = 0;
    int displayH = 0;
    glfwGetFramebufferSize(window, &displayW, &displayH);
    glViewport(0, 0, displayW, displayH);
    const ImVec4 bg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    glClearColor(bg.x, bg.y, bg.z, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    glfwSwapBuffers(window);

    // Autosave window state when the user resizes (throttled).
    {
        int w = 0;
        int h = 0;
        glfwGetWindowSize(window, &w, &h);
        if (w > 0 && h > 0 && (w != m_savedW || h != m_savedH)) {
            double now = glfwGetTime();
            if (now - m_lastSettingsSave >= 0.75) {
                m_lastSettingsSave = now;
                saveSettingsNow();
            }
        }
    }

    // Render the projection window (its own context).
    m_projection.render();
}

int Application::run() {
    if (!init()) {
        return 1;
    }

    while (!glfwWindowShouldClose(static_cast<GLFWwindow*>(m_window))) {
        newFrame();
    }

    shutdown();
    return 0;
}
#endif


#if defined(__ANDROID__)
namespace {
EGLDisplay g_eglDisplay = EGL_NO_DISPLAY;
EGLContext g_eglContext = EGL_NO_CONTEXT;
EGLSurface g_eglSurface = EGL_NO_SURFACE;
ANativeWindow* g_nativeWindow = nullptr;
}  // namespace

bool Application::initAndroid(void* nativeWindow) {
    if (!m_database.isOpen() && !initCore()) {
        return false;
    }

    std::error_code dirEc;
    const fs::path notesRoot =
        platform::pathFromUtf8(m_project.rootPath());
    if (m_project.rootPath().empty() ||
        !m_storage->isDirectory(notesRoot)) {
        const fs::path notesDir = platform::configDir() / "notes";
        fs::create_directories(notesDir, dirEc);
        openNotesFolder(notesDir);
    }
    if (m_images.root().empty() ||
        !m_storage->isDirectory(m_images.root())) {
        const fs::path imagesDir = platform::configDir() / "images";
        fs::create_directories(imagesDir, dirEc);
        openImagesFolder(imagesDir);
    }

    if (g_eglDisplay != EGL_NO_DISPLAY) {
        return true;
    }
    if (!nativeWindow) {
        return false;
    }
    g_nativeWindow = static_cast<ANativeWindow*>(nativeWindow);
    ANativeWindow_acquire(g_nativeWindow);

    bool displayInitialized = false;
    auto fail = [&]() {
        if (g_eglDisplay != EGL_NO_DISPLAY) {
            if (displayInitialized) {
                eglMakeCurrent(g_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE,
                               EGL_NO_CONTEXT);
                if (g_eglSurface != EGL_NO_SURFACE) {
                    eglDestroySurface(g_eglDisplay, g_eglSurface);
                    g_eglSurface = EGL_NO_SURFACE;
                }
                if (g_eglContext != EGL_NO_CONTEXT) {
                    eglDestroyContext(g_eglDisplay, g_eglContext);
                    g_eglContext = EGL_NO_CONTEXT;
                }
                eglTerminate(g_eglDisplay);
            }
            g_eglDisplay = EGL_NO_DISPLAY;
        }
        if (g_nativeWindow) {
            ANativeWindow_release(g_nativeWindow);
            g_nativeWindow = nullptr;
        }
        return false;
    };

    g_eglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_eglDisplay == EGL_NO_DISPLAY) {
        return fail();
    }
    if (eglInitialize(g_eglDisplay, nullptr, nullptr) != EGL_TRUE) {
        return fail();
    }
    displayInitialized = true;

    const EGLint configAttrs[] = {
        EGL_BLUE_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_RED_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE};
    EGLint configCount = 0;
    if (eglChooseConfig(g_eglDisplay, configAttrs, nullptr, 0,
                        &configCount) != EGL_TRUE ||
        configCount == 0) {
        return fail();
    }
    EGLConfig config = nullptr;
    eglChooseConfig(g_eglDisplay, configAttrs, &config, 1, &configCount);
    EGLint visual = 0;
    eglGetConfigAttrib(g_eglDisplay, config, EGL_NATIVE_VISUAL_ID, &visual);
    ANativeWindow_setBuffersGeometry(g_nativeWindow, 0, 0, visual);

    const EGLint contextAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_eglContext =
        eglCreateContext(g_eglDisplay, config, EGL_NO_CONTEXT, contextAttrs);
    if (g_eglContext == EGL_NO_CONTEXT) {
        return fail();
    }
    g_eglSurface = eglCreateWindowSurface(
        g_eglDisplay, config,
        reinterpret_cast<EGLNativeWindowType>(g_nativeWindow), nullptr);
    if (g_eglSurface == EGL_NO_SURFACE) {
        return fail();
    }
    if (eglMakeCurrent(g_eglDisplay, g_eglSurface, g_eglSurface,
                       g_eglContext) != EGL_TRUE) {
        return fail();
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGuiIO& io = ImGui::GetIO();
    applyTheme(m_settings.theme);
    loadFonts(io);
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable |
                      ImGuiConfigFlags_NavEnableKeyboard;
    m_iniPath = defaultIniPath();
    m_needsDefaultLayout = !fs::exists(platform::pathFromUtf8(m_iniPath));
    io.IniFilename = m_iniPath.c_str();
    ImGui::GetStyle().ScaleAllSizes(2.0f);
    ImGui::GetStyle().FontScaleDpi = 2.0f;

    ImGui_ImplAndroid_Init(g_nativeWindow);
    ImGui_ImplOpenGL3_Init("#version 300 es");

    // Show the projection on an external display automatically at startup.
    m_projection.open(0);
    return true;
}

void Application::frameAndroid() {
    if (g_eglDisplay == EGL_NO_DISPLAY || g_eglSurface == EGL_NO_SURFACE) {
        return;
    }

    std::string pickedUri;
    int pickedKind = -1;
    if (platform::androidPollFolderPick(pickedUri, pickedKind)) {
        if (pickedKind == 0) {
            openNotesFolder(platform::pathFromUtf8(pickedUri));
        } else if (pickedKind == 1) {
            openImagesFolder(platform::pathFromUtf8(pickedUri));
        }
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplAndroid_NewFrame();
    ImGui::NewFrame();

    draw();
    ImGui::Render();

    m_projection.render();

    EGLint width = 0;
    EGLint height = 0;
    eglQuerySurface(g_eglDisplay, g_eglSurface, EGL_WIDTH, &width);
    eglQuerySurface(g_eglDisplay, g_eglSurface, EGL_HEIGHT, &height);
    if (width <= 0 || height <= 0) {
        return;
    }
    glViewport(0, 0, width, height);
    const ImVec4 bg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    glClearColor(bg.x, bg.y, bg.z, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    eglSwapBuffers(g_eglDisplay, g_eglSurface);
}

void Application::shutdownAndroid() {
    saveWindowState();
    if (g_eglDisplay != EGL_NO_DISPLAY && g_eglSurface != EGL_NO_SURFACE &&
        g_eglContext != EGL_NO_CONTEXT) {
        eglMakeCurrent(g_eglDisplay, g_eglSurface, g_eglSurface, g_eglContext);
    }
    m_projection.close();
    if (ImGui::GetCurrentContext()) {
        MarkdownRenderer::clearImageCache();
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplAndroid_Shutdown();
        ImGui::DestroyContext();
    }
    if (g_eglDisplay != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        if (g_eglSurface != EGL_NO_SURFACE) {
            eglDestroySurface(g_eglDisplay, g_eglSurface);
        }
        if (g_eglContext != EGL_NO_CONTEXT) {
            eglDestroyContext(g_eglDisplay, g_eglContext);
        }
        eglTerminate(g_eglDisplay);
    }
    g_eglDisplay = EGL_NO_DISPLAY;
    g_eglContext = EGL_NO_CONTEXT;
    g_eglSurface = EGL_NO_SURFACE;
    if (g_nativeWindow) {
        ANativeWindow_release(g_nativeWindow);
        g_nativeWindow = nullptr;
    }
}
#endif

}  // namespace ab