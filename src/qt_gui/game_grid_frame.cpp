// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QHeaderView>
#include "common/path_util.h"
#include "core/emulator_state.h"
#include "game_grid_frame.h"
#include "main_window.h"
#include "qt_gui/compatibility_info.h"

GameGridFrame::GameGridFrame(std::shared_ptr<gui_settings> gui_settings,
                             std::shared_ptr<GameInfoClass> game_info_get,
                             std::shared_ptr<CompatibilityInfoClass> compat_info_get,
                             std::shared_ptr<IpcClient> ipc_client, QWidget* parent)
    : QTableWidget(parent), m_gui_settings(std::move(gui_settings)), m_game_info(game_info_get),
      m_compat_info(compat_info_get), m_ipc_client(ipc_client) {
    icon_size = m_gui_settings->GetValue(gui::gg_icon_size).toInt();
    windowWidth = parent->width();
    this->setShowGrid(false);
    this->setEditTriggers(QAbstractItemView::NoEditTriggers);
    this->setSelectionBehavior(QAbstractItemView::SelectItems);
    this->setSelectionMode(QAbstractItemView::SingleSelection);
    this->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    this->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    this->verticalScrollBar()->installEventFilter(this);
    this->verticalScrollBar()->setSingleStep(20);
    this->horizontalScrollBar()->setSingleStep(20);
    this->horizontalHeader()->setVisible(false);
    this->verticalHeader()->setVisible(false);
    this->setContextMenuPolicy(Qt::CustomContextMenu);
    PopulateGameGrid(m_game_info->m_games, false);

    connect(this, &QTableWidget::currentCellChanged, this, &GameGridFrame::onCurrentCellChanged);

    connect(this->verticalScrollBar(), &QScrollBar::valueChanged, this,
            &GameGridFrame::RefreshGridBackgroundImage);
    connect(this->horizontalScrollBar(), &QScrollBar::valueChanged, this,
            &GameGridFrame::RefreshGridBackgroundImage);
    connect(this, &QTableWidget::customContextMenuRequested, this, [=, this](const QPoint& pos) {
        int changedFavorite = m_gui_context_menus.RequestGameMenu(
            pos, m_game_info->m_games, m_compat_info, m_gui_settings, m_ipc_client, this, false,
            [mw = QPointer<MainWindow>(qobject_cast<MainWindow*>(this->window()))](
                const QStringList& args, bool apply_patches) {
                if (mw)
                    mw->StartGameWithArgs(args, apply_patches);
            });
        PopulateGameGrid(m_game_info->m_games, false);
    });

    connect(&m_gui_context_menus, &GuiContextMenus::RequestGameListRefresh, this,
            &GameGridFrame::RequestRefreshGrid);
}

void GameGridFrame::onCurrentCellChanged(int currentRow, int currentColumn, int previousRow,
                                         int previousColumn) {
    // Early exit for invalid indices
    if (currentRow < 0 || currentColumn < 0) {
        cellClicked = false;
        validCellSelected = false;
        BackgroundMusicPlayer::getInstance().stopMusic();
        return;
    }

    crtRow = currentRow;
    crtColumn = currentColumn;
    columnCnt = this->columnCount();

    // Prevent integer overflow
    if (columnCnt <= 0 || crtRow > (std::numeric_limits<int>::max() / columnCnt)) {
        cellClicked = false;
        validCellSelected = false;
        BackgroundMusicPlayer::getInstance().stopMusic();
        return;
    }

    auto itemID = (crtRow * columnCnt) + currentColumn;
    if (itemID < 0 || itemID > m_game_info->m_games.count() - 1) {
        cellClicked = false;
        validCellSelected = false;
        BackgroundMusicPlayer::getInstance().stopMusic();
        return;
    }

    cellClicked = true;
    validCellSelected = true;
    SetGridBackgroundImage(crtRow, crtColumn);
    auto snd0Path = QString::fromStdString(m_game_info->m_games[itemID].snd0_path.string());
    PlayBackgroundMusic(snd0Path);
}

void GameGridFrame::PlayBackgroundMusic(QString path) {
    if (path.isEmpty() || !m_gui_settings->GetValue(gui::gl_playBackgroundMusic).toBool() ||
        EmulatorState::GetInstance()->IsGameRunning()) {
        BackgroundMusicPlayer::getInstance().stopMusic();
        return;
    }
    BackgroundMusicPlayer::getInstance().playMusic(path);
}

void GameGridFrame::PopulateGameGrid(QVector<GameInfo> m_games_search, bool fromSearch) {
    this->crtRow = -1;
    this->crtColumn = -1;
    QVector<GameInfo> m_games_;
    this->clearContents();
    if (fromSearch) {
        SortByFavorite(&m_games_search);
        m_games_ = m_games_search;
        // Launching and the context menu look games up by tile position in m_games.
        m_game_info->m_games = m_games_search;
    } else {
        SortByFavorite(&(m_game_info->m_games));
        m_games_ = m_game_info->m_games;
    }
    m_games_shared = std::make_shared<QVector<GameInfo>>(m_games_);
    icon_size =
        m_gui_settings->GetValue(gui::gg_icon_size).toInt(); // update icon size for resize event.

    const bool showCompatibility = m_gui_settings->GetValue(gui::glc_showCompatibility).toBool();

    int gamesPerRow = windowWidth / (icon_size + 20); // 2 x cell widget border size.
    int row = 0;
    int gameCounter = 0;
    int rowCount = m_games_.size() / gamesPerRow;
    if (m_games_.size() % gamesPerRow != 0) {
        rowCount += 1; // Add an extra row for the remainder
    }

    int column = 0;
    this->setColumnCount(gamesPerRow);
    this->setRowCount(rowCount);
    for (int i = 0; i < m_games_.size(); i++) {
        QWidget* widget = new QWidget();
        QVBoxLayout* layout = new QVBoxLayout();

        QWidget* image_container = new QWidget();
        image_container->setFixedSize(icon_size, icon_size);

        QLabel* image_label = new QLabel(image_container);
        QImage icon = m_games_[gameCounter].icon().scaled(
            QSize(icon_size, icon_size), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        image_label->setFixedSize(icon.width(), icon.height());
        image_label->setPixmap(QPixmap::fromImage(icon));
        image_label->move(0, 0);
        SetFavoriteIcon(image_container, m_games_, gameCounter);
        SetGameConfigIcon(image_container, m_games_, gameCounter);
        CompatibilityStatus compat_status = CompatibilityStatus::Unknown;
        if (showCompatibility) {
            compat_status =
                m_compat_info->GetCompatibilityInfo(m_games_[gameCounter].serial).status;
            SetCompatibilityIcon(image_container, compat_status);
        }

        layout->addWidget(image_container);
        if (m_gui_settings->GetValue(gui::gg_showSerial).toBool()) {
            QLabel* name_label = new QLabel(QString::fromStdString(m_games_[gameCounter].serial));
            name_label->setAlignment(Qt::AlignHCenter);
            layout->addWidget(name_label);

            // Resizing of font-size.
            float fontSize = (m_gui_settings->GetValue(gui::gg_icon_size).toInt() / 5.5f);
            QString styleSheet =
                QString("color: white; font-weight: bold; font-size: %1px;").arg(fontSize);
            name_label->setStyleSheet(styleSheet);

            QGraphicsDropShadowEffect* shadowEffect = new QGraphicsDropShadowEffect();
            shadowEffect->setBlurRadius(5);               // Set the blur radius of the shadow
            shadowEffect->setColor(QColor(0, 0, 0, 160)); // Set the color and opacity of the shadow
            shadowEffect->setOffset(2, 2);                // Set the offset of the shadow

            name_label->setGraphicsEffect(shadowEffect);
        }
        widget->setLayout(layout);
        QString tooltipText = QString::fromStdString(m_games_[gameCounter].name + " (" +
                                                     m_games_[gameCounter].version + ", " +
                                                     m_games_[gameCounter].region + ")");
        if (showCompatibility) {
            tooltipText += "\n" + tr("Compatibility") + ": " +
                           m_compat_info->GetCompatStatusString(compat_status);
        }
        widget->setToolTip(tooltipText);
        QString tooltipStyle = QString("QToolTip {"
                                       "background-color: #ffffff;"
                                       "color: #000000;"
                                       "border: 1px solid #000000;"
                                       "padding: 2px;"
                                       "font-size: 12px; }");
        widget->setStyleSheet(tooltipStyle);
        this->setCellWidget(row, column, widget);

        column++;
        if (column == gamesPerRow) {
            column = 0;
            row++;
        }

        gameCounter++;
        if (gameCounter >= m_games_.size()) {
            break;
        }
    }
    m_games_.clear();
    this->resizeRowsToContents();
    this->resizeColumnsToContents();
}

void GameGridFrame::SetGridBackgroundImage(int row, int column) {
    int itemID = (row * this->columnCount()) + column;
    QWidget* item = this->cellWidget(row, column);
    if (!item) {
        // handle case where no item was clicked
        return;
    }

    // If background images are hidden, clear the background image
    if (!m_gui_settings->GetValue(gui::gl_showBackgroundImage).toBool()) {
        backgroundImage = QImage();
        m_last_opacity = -1;         // Reset opacity tracking when disabled
        m_current_game_path.clear(); // Reset current game path
        RefreshGridBackgroundImage();
        return;
    }

    const auto& game = (*m_games_shared)[itemID];
    const int opacity = m_gui_settings->GetValue(gui::gl_backgroundImageOpacity).toInt();

    // Recompute if opacity changed or we switched to a different game
    if (opacity != m_last_opacity || game.pic_path != m_current_game_path) {
        QImage original_image(QString::fromStdString(game.pic_path.string()));
        if (!original_image.isNull()) {
            backgroundImage = m_game_list_utils.ChangeImageOpacity(
                original_image, original_image.rect(), opacity / 100.0f);
            m_last_opacity = opacity;
            m_current_game_path = game.pic_path;
        }
    }

    RefreshGridBackgroundImage();
}

void GameGridFrame::RefreshGridBackgroundImage() {
    QPalette palette;
    if (!backgroundImage.isNull() &&
        m_gui_settings->GetValue(gui::gl_showBackgroundImage).toBool()) {
        QSize widgetSize = size();
        QPixmap scaledPixmap =
            QPixmap::fromImage(backgroundImage)
                .scaled(widgetSize, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
        int x = (widgetSize.width() - scaledPixmap.width()) / 2;
        int y = (widgetSize.height() - scaledPixmap.height()) / 2;
        QPixmap finalPixmap(widgetSize);
        finalPixmap.fill(Qt::transparent);
        QPainter painter(&finalPixmap);
        painter.drawPixmap(x, y, scaledPixmap);
        palette.setBrush(QPalette::Base, QBrush(finalPixmap));
    }
    QColor transparentColor = QColor(135, 206, 235, 40);
    palette.setColor(QPalette::Highlight, transparentColor);
    this->setPalette(palette);
    this->viewport()->setPalette(palette);
}

void GameGridFrame::resizeEvent(QResizeEvent* event) {
    QTableWidget::resizeEvent(event);
    RefreshGridBackgroundImage();
}

bool GameGridFrame::IsValidCellSelected() {
    return validCellSelected;
}

void GameGridFrame::SetFavoriteIcon(QWidget* parentWidget, QVector<GameInfo> m_games_,
                                    int gameCounter) {
    QString serialStr = QString::fromStdString(m_games_[gameCounter].serial);
    QList<QString> list = gui_settings::Var2List(m_gui_settings->GetValue(gui::favorites_list));
    bool isFavorite = list.contains(serialStr);

    QLabel* label = new QLabel(parentWidget);
    label->setPixmap(QPixmap(":images/favorite_icon.png")
                         .scaled(icon_size / 3.8, icon_size / 3.8, Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation));
    label->move(icon_size - icon_size / 4, 2);
    label->raise();
    label->setVisible(isFavorite);
    label->setObjectName("favoriteIcon");
}

void GameGridFrame::SetGameConfigIcon(QWidget* parentWidget, QVector<GameInfo> m_games_,
                                      int gameCounter) {
    std::string serialStr = m_games_[gameCounter].serial;

    bool hasGameConfig = std::filesystem::exists(
        Common::FS::GetUserPath(Common::FS::PathType::CustomConfigs) / (serialStr + ".json"));

    QLabel* label = new QLabel(parentWidget);
    label->setPixmap(QPixmap(":images/game_settings.png")
                         .scaled(icon_size / 3.8, icon_size / 3.8, Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation));
    label->move(2, 2);
    label->raise();
    label->setVisible(hasGameConfig);
    label->setObjectName("gameConfigIcon");
}

void GameGridFrame::SetCompatibilityIcon(QWidget* parentWidget, CompatibilityStatus status) {
    // Same colors as the Compatibility column of the list view.
    QString color;
    switch (status) {
    case CompatibilityStatus::Unknown:
        color = QStringLiteral("#000000");
        break;
    case CompatibilityStatus::Nothing:
        color = QStringLiteral("#FB2C36");
        break;
    case CompatibilityStatus::Boots:
        color = QStringLiteral("#F0B100");
        break;
    case CompatibilityStatus::Menus:
        color = QStringLiteral("#8E51FF");
        break;
    case CompatibilityStatus::Ingame:
        color = QStringLiteral("#2B7FFF");
        break;
    case CompatibilityStatus::Playable:
        color = QStringLiteral("#00C950");
        break;
    }

    const int dot_size = std::clamp(icon_size / 6, 12, 28);
    QLabel* label = new QLabel(parentWidget);
    label->setFixedSize(dot_size, dot_size);
    label->setStyleSheet(QString("background-color: %1; border: 1px solid white; "
                                 "border-radius: %2px;")
                             .arg(color)
                             .arg(dot_size / 2));
    label->move(2, icon_size - dot_size - 2);
    label->raise();
    label->setObjectName("compatibilityIcon");
}

void GameGridFrame::SortByFavorite(QVector<GameInfo>* game_list) {
    std::sort(game_list->begin(), game_list->end(), [this](const GameInfo& a, const GameInfo& b) {
        return this->CompareWithFavorite(a, b);
    });
}

bool GameGridFrame::CompareWithFavorite(GameInfo a, GameInfo b) {
    std::string serial_a = a.serial;
    std::string serial_b = b.serial;
    QString serialStr_a = QString::fromStdString(a.serial);
    QString serialStr_b = QString::fromStdString(b.serial);
    QList<QString> list = gui_settings::Var2List(m_gui_settings->GetValue(gui::favorites_list));
    bool isFavorite_a = list.contains(serialStr_a);
    bool isFavorite_b = list.contains(serialStr_b);
    if (isFavorite_a != isFavorite_b) {
        return isFavorite_a;
    } else {
        std::string name_a = a.name, name_b = b.name;
        std::transform(name_a.begin(), name_a.end(), name_a.begin(), ::tolower);
        std::transform(name_b.begin(), name_b.end(), name_b.begin(), ::tolower);
        return name_a < name_b;
    }
}
