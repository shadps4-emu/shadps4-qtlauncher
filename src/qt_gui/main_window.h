// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QActionGroup>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QProcess>
#include <QTranslator>

#include "background_music_player.h"
#include "common/path_util.h"
#include "compatibility_info.h"
#include "core/file_format/psf.h"
#include "elf_viewer.h"
#include "game_grid_frame.h"
#include "game_info.h"
#include "game_list_frame.h"
#include "game_list_utils.h"
#include "gui_settings.h"
#include "ipc/ipc_client.h"
#include "main_window_themes.h"
#include "main_window_ui.h"

class MainWindow : public QMainWindow {
    Q_OBJECT
signals:
    void WindowResized(QResizeEvent* event);

public:
    explicit MainWindow(QWidget* parent = nullptr, bool log_to_terminal = false);
    ~MainWindow();
    bool Init();
    void InstallDirectory();
    void StartGame();
    void StartGameWithArgs(QStringList args = {}, bool apply_patches = true);
    void StartEmulator(std::filesystem::path path, QStringList args = {},
                       bool apply_patches = true);
    void StartEmulatorExecutable(std::filesystem::path emupath, QString gameArg,
                                 QStringList args = {}, bool disable_ipc = false);
    void PauseGame();
    void StopGame();
    void RestartGame();
    void LoadVersionComboBox();
    bool showLabels;
    std::shared_ptr<IpcClient> m_ipc_client;

private Q_SLOTS:
    void ConfigureGuiFromSettings();
    void SaveWindowState();
    void SearchGameTable(const QString& text);
    void ShowGameList();
    void RefreshGameTable();
    void ForceRefreshGameTable();
    void RefreshGameTableForSerial(const QString& serial);
    void HandleResize(QResizeEvent* event);
    void OnLanguageChanged(const QString& locale);
    void toggleLabelsUnderIcons();

private:
    Ui_MainWindow* ui;
    void AddUiWidgets();
    void UpdateToolbarLabels();
    void UpdateToolbarButtons();
    QWidget* createButtonWithLabel(QPushButton* button, const QString& labelText, bool showLabel);
    void CreateActions();
    void toggleFullscreen();
    void CreateRecentGameActions();
    void CreateDockWindows(bool newDock);
    void LoadGameLists();
    void ReloadGameTable(bool force_size_refresh, const QString& force_size_serial = {});
    void onGameClosed();
    void RunGame();

#ifdef ENABLE_UPDATER
    void CheckUpdateMain(bool checkSave);
#endif
    void CreateConnects();
    void PrepareLogFile(const QString& work_dir, const QStringList& args);
    void SetLastUsedTheme();
    void SetLastIconSizeBullet();
    void SetUiIcons(bool isWhite);
    void BootGame();
    void OpenSettingsDialog(bool open_paths_tab = false);
    void AddRecentFiles(QString filePath);
    void LoadTranslation();
    void PlayBackgroundMusic();
    QIcon RecolorIcon(const QIcon& icon, bool isWhite);
    void RestartEmulator();

    bool isIconBlack = false;
    bool isTableList = true;
    bool isWhite = false;
    bool is_paused = false;
    std::string runningGameSerial = "";

    QActionGroup* m_icon_size_act_group = nullptr;
    QActionGroup* m_list_mode_act_group = nullptr;
    QActionGroup* m_theme_act_group = nullptr;
    QActionGroup* m_recent_files_group = nullptr;
    // Dockable widget frames
    WindowThemes m_window_themes;
    GameListUtils m_game_list_utils;
    QScopedPointer<QDockWidget> m_dock_widget;
    // Game Lists
    QScopedPointer<GameListFrame> m_game_list_frame;
    QScopedPointer<GameGridFrame> m_game_grid_frame;
    QScopedPointer<ElfViewer> m_elf_viewer;
    // Status Bar.
    QScopedPointer<QStatusBar> statusBar;
    QLabel* statusLabel = nullptr;

    PSF psf;

    std::shared_ptr<GameInfoClass> m_game_info = std::make_shared<GameInfoClass>();
    std::shared_ptr<CompatibilityInfoClass> m_compat_info =
        std::make_shared<CompatibilityInfoClass>();

    QTranslator* translator;
    std::shared_ptr<gui_settings> m_gui_settings;

    std::filesystem::path last_game_path;
    bool last_game_patches = true;

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;

    void dragEnterEvent(QDragEnterEvent* event1) override {
        if (event1->mimeData()->hasUrls()) {
            event1->acceptProposedAction();
        }
    }

    void dropEvent(QDropEvent* event) override;

    void resizeEvent(QResizeEvent* event) override;

    std::filesystem::path last_install_dir = "";
    bool delete_file_on_install = false;
    bool use_for_all_queued = false;
};
