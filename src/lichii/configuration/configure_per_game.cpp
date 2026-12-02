// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/algorithm/string/replace.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <QAbstractButton>
#include <QByteArray>
#include <QCheckBox>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHash>
#include <QIcon>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QSpinBox>
#include <QStandardPaths>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/nextendo.h"
#include "common/nextendo_game_catalog.h"
#include "common/settings_enums.h"
#include "common/settings_input.h"
#include "common/string_util.h"
#include "configuration/shared_widget.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/xts_archive.h"
#include "core/loader/loader.h"
#include "frontend_common/config.h"
#include "lichii/configuration/configuration_shared.h"
#include "lichii/configuration/configure_applets.h"
#include "lichii/configuration/configure_audio.h"
#include "lichii/configuration/configure_cpu.h"
#include "lichii/configuration/configure_graphics.h"
#ifdef HAS_LSFG4
#include "lichii/configuration/lsfg4_panel.h"
#endif
#include "lichii/configuration/configure_graphics_advanced.h"
#include "lichii/configuration/configure_graphics_extensions.h"
#include "lichii/configuration/configure_input_per_game.h"
#include "lichii/configuration/configure_network.h"
#include "lichii/configuration/configure_per_game.h"
#include "lichii/configuration/configure_per_game_addons.h"
#include "lichii/configuration/configure_profile_manager.h"
#include "lichii/configuration/configure_system.h"
#include "lichii/configuration/iidb_artwork_dialog.h"
#include "lichii/configuration/iidb_key_dialog.h"
#include "lichii/configuration/per_game_artwork_policy.h"
#include "lichii/configuration/settings_dialog.h"
#include "lichii/configuration/steamgriddb_match_dialog.h"
#include "lichii/game/artwork_image.h"
#include "lichii/mod_store/mod_store_install.h"
#include "lichii/nup_dialogs.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/hero_art.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_metrics.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/util/steamgriddb.h"
#include "lichii/util/util.h"
#include "qt_common/abstract/frontend.h"
#include "qt_common/config/shared_translation.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/game.h"
#include "qt_common/util/vk.h"
#include "ui_configure_per_game.h"

namespace {

constexpr auto MaxIconBytes = ArtworkImage::MaxBytes;
#ifdef LICHII_NX_TOOLS
constexpr bool kNxToolsEnabled = true;
#else
constexpr bool kNxToolsEnabled = false;
#endif

QImage ReadIconFile(const QString& path) {
    const QFileInfo info(path);
    if (!info.isFile() || info.size() > MaxIconBytes) {
        return {};
    }
    QFile image_file(path);
    if (!image_file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return ArtworkImage::Decode(image_file.read(MaxIconBytes + 1));
}

struct DetectionBudget {
    std::shared_ptr<std::atomic_bool> cancel;
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{20};
    int requests_left = 24;

    bool Stopped() const {
        return cancel->load() || std::chrono::steady_clock::now() >= deadline;
    }
};

std::string NormalizeGameSlug(std::string title) {
    title = Common::ToLower(title);
    boost::replace_all(title, "é", "e");
    boost::replace_all(title, "è", "e");
    boost::replace_all(title, "ê", "e");
    boost::replace_all(title, "ō", "o");
    std::replace(title.begin(), title.end(), ' ', '-');
    std::replace(title.begin(), title.end(), '_', '-');
    std::erase_if(title, [](unsigned char c) { return !std::isalnum(c) && c != '-'; });
    title.erase(title.begin(),
                std::find_if(title.begin(), title.end(), [](char ch) { return ch != '-'; }));
    title.erase(std::find_if(title.rbegin(), title.rend(), [](char ch) { return ch != '-'; }).base(),
                title.end());
    title.erase(std::unique(title.begin(), title.end(),
                            [](char a, char b) { return a == '-' && b == '-'; }),
                title.end());
    return title;
}

std::string ResolveGameNameAlias(const std::string& raw_name, u64 title_id) {
    static const std::unordered_map<u64, std::string> by_title_id{
        {0x0400C3F00006E000ULL, "Mario Kart World"},
        {0x0100000000010000ULL, "Super Mario Odyssey"},
        {0x0100152000022000ULL, "Mario Kart 8 Deluxe"},
        {0x01007EF00011E000ULL, "The Legend of Zelda: Breath of the Wild"},
        {0x0100F2C0115B6000ULL, "The Legend of Zelda: Tears of the Kingdom"},
        {0x01006A800016E000ULL, "Super Smash Bros. Ultimate"},
        {0x01006F8002326000ULL, "Animal Crossing: New Horizons"},
    };
    static const std::unordered_map<std::string, std::string> by_alias{
        {"mkw", "Mario Kart World"},
        {"mariokartworld", "Mario Kart World"},
        {"mario-kart-world", "Mario Kart World"},
        {"dkb", "Donkey Kong Bananza"},
        {"donkeykongbananza", "Donkey Kong Bananza"},
        {"kar", "Kirby Air Riders"},
        {"kirbyairriders", "Kirby Air Riders"},
        {"mp4", "Metroid Prime 4: Beyond"},
        {"metroidprime4", "Metroid Prime 4: Beyond"},
        {"plza", "Pokemon Legends: Z-A"},
        {"pokemonlegendsza", "Pokemon Legends: Z-A"},
        {"mk8", "Mario Kart 8 Deluxe"},
        {"mk8d", "Mario Kart 8 Deluxe"},
        {"smo", "Super Mario Odyssey"},
        {"botw", "The Legend of Zelda: Breath of the Wild"},
        {"totk", "The Legend of Zelda: Tears of the Kingdom"},
        {"ssbu", "Super Smash Bros. Ultimate"},
        {"acnh", "Animal Crossing: New Horizons"},
        {"smbw", "Super Mario Bros. Wonder"},
        {"splatoon3", "Splatoon 3"},
        {"xc3", "Xenoblade Chronicles 3"},
        {"lm3", "Luigi's Mansion 3"},
        {"pikmin4", "Pikmin 4"},
    };
    const std::string slug = NormalizeGameSlug(raw_name);
    if (const auto it = by_alias.find(slug); it != by_alias.end()) {
        return it->second;
    }
    if (slug.empty()) {
        if (const auto it = by_title_id.find(title_id); it != by_title_id.end()) {
            return it->second;
        }
    }
    return raw_name;
}

std::string UrlEncode(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

std::optional<std::string> HttpGetUrl(const std::string& full_url, DetectionBudget& budget,
                                      size_t max_bytes = MaxIconBytes) {
    if (budget.Stopped() || budget.requests_left <= 0 || full_url.size() > 4096) {
        return std::nullopt;
    }
    const QUrl url(QString::fromStdString(full_url), QUrl::StrictMode);
    const auto host = url.host();
    if (!url.isValid() || url.scheme() != QStringLiteral("https") ||
        !url.userInfo().isEmpty() || url.port(-1) != -1 || url.hasFragment() ||
        (host != QStringLiteral("raw.githubusercontent.com") &&
         host != QStringLiteral("en.wikipedia.org") &&
         host != QStringLiteral("upload.wikimedia.org") &&
         host != QStringLiteral("www.bing.com") && host != QStringLiteral("th.bing.com") &&
         host != QStringLiteral("tse1.mm.bing.com") && host != QStringLiteral("tse2.mm.bing.com") &&
         host != QStringLiteral("tse3.mm.bing.com") &&
         host != QStringLiteral("tse4.mm.bing.com"))) {
        return std::nullopt;
    }
    --budget.requests_left;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        budget.deadline - std::chrono::steady_clock::now());
    if (budget.Stopped() || remaining.count() <= 0) {
        return std::nullopt;
    }

    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    request.setRawHeader("User-Agent", "Eden icon lookup");
    request.setRawHeader("Accept-Encoding", "identity");

    std::string body;
    bool failed = false;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QTimer cancellation;
    auto* reply = manager.get(request);
    reply->setReadBufferSize(64 * 1024);

    const auto abort = [&] {
        failed = true;
        reply->abort();
        loop.quit();
    };
    const auto receive = [&] {
        if (failed || budget.Stopped() ||
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
            abort();
            return;
        }
        const auto data = reply->read(static_cast<qint64>(max_bytes - body.size()) + 1);
        if (static_cast<size_t>(data.size()) > max_bytes - body.size()) {
            abort();
            return;
        }
        body.append(data.constData(), static_cast<size_t>(data.size()));
    };
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, receive);
    QObject::connect(reply, &QNetworkReply::finished, &loop, [&] { loop.quit(); });
    QObject::connect(&timeout, &QTimer::timeout, &loop, abort);
    QObject::connect(&cancellation, &QTimer::timeout, &loop, [&] {
        if (budget.Stopped()) {
            abort();
        }
    });
    timeout.start(static_cast<int>(std::min(std::chrono::milliseconds{5000}, remaining).count()));
    cancellation.start(50);
    if (!reply->isFinished()) {
        loop.exec();
    }
    if (!failed) {
        receive();
    }
    if (failed || budget.Stopped() || reply->error() != QNetworkReply::NoError || body.empty()) {
        return std::nullopt;
    }
    return body;
}

int ScoreCandidateTitle(const std::string& candidate, const std::string& query) {
    const std::string c_slug = NormalizeGameSlug(candidate);
    const std::string q_slug = NormalizeGameSlug(query);
    if (c_slug.empty() || q_slug.empty()) {
        return -1000;
    }
    if (c_slug == q_slug) {
        return 1000;
    }
    int score = 0;
    if (c_slug.starts_with(q_slug + "-") || q_slug.starts_with(c_slug + "-")) {
        score += 750 - static_cast<int>(std::abs(static_cast<long>(c_slug.size()) -
                                                 static_cast<long>(q_slug.size())));
    } else if (c_slug.find(q_slug) != std::string::npos) {
        score += 600;
    }
    const auto split_words = [](const std::string& s) {
        std::set<std::string> words;
        std::size_t start = 0;
        while (start < s.size()) {
            const auto dash = s.find('-', start);
            const auto word = s.substr(start, dash - start);
            if (!word.empty()) {
                words.insert(word);
            }
            if (dash == std::string::npos) {
                break;
            }
            start = dash + 1;
        }
        return words;
    };
    const auto q_words = split_words(q_slug);
    const auto c_words = split_words(c_slug);
    int overlap = 0;
    for (const auto& w : q_words) {
        if (c_words.contains(w)) {
            ++overlap;
        }
    }
    score += overlap * 120 - static_cast<int>(c_words.size()) * 10;
    const std::string lower_cand = Common::ToLower(candidate);
    if (lower_cand.find("(series)") != std::string::npos ||
        lower_cand.find("(character)") != std::string::npos ||
        lower_cand.find("soundtrack") != std::string::npos) {
        score -= 400;
    }
    return score;
}

class RoundedBox final : public QWidget {
public:
    RoundedBox(QColor fill_, QColor stroke_, qreal radius_)
        : fill{fill_}, stroke{stroke_}, radius{radius_} {
        setProperty("spotlightTransparent", true);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(stroke.alpha() == 0 ? QPen(Qt::NoPen) : QPen(stroke, 1));
        painter.setBrush(fill);
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }

private:
    QColor fill;
    QColor stroke;
    qreal radius;
};

enum class NoteKind { Info, Warning, Error };

/// A rounded strip with an icon and wrapped text (Paper: note strip, radius 14, 13/18 text).
RoundedBox* NoteStrip(QLabel* text, NoteKind kind) {
    struct Tint {
        QColor fill;
        QColor stroke;
        QColor ink;
        QColor icon;
        QString glyph;
    };
    const Tint tint = kind == NoteKind::Warning
                          ? Tint{Spotlight::Color::WithAlpha(Spotlight::Color::Warning(), 0x14),
                                 Spotlight::Color::WithAlpha(Spotlight::Color::Warning(), 0x33),
                                 Spotlight::Color::WarningText(), Spotlight::Color::Warning(),
                                 QStringLiteral("warning-circle")}
                      : kind == NoteKind::Error
                          ? Tint{Spotlight::Color::WithAlpha(Spotlight::Color::Destructive(), 0x1f),
                                 Spotlight::Color::WithAlpha(Spotlight::Color::Destructive(), 0x40),
                                 Spotlight::Color::DestructiveText(),
                                 Spotlight::Color::AccentLight(), QStringLiteral("warning-circle")}
                          : Tint{Spotlight::Color::Ink(0x0a), Spotlight::Color::StrokeSubtle(),
                                 Spotlight::Color::TextSoft(), Spotlight::Color::TextSecondary(),
                                 QStringLiteral("info")};
    auto* box = new RoundedBox(tint.fill, tint.stroke, 14);
    auto* layout = new QHBoxLayout(box);
    layout->setContentsMargins(14, 12, 14, 12);
    layout->setSpacing(10);
    auto* icon = new QLabel;
    icon->setFixedSize(16, 18);
    icon->setAlignment(Qt::AlignCenter);
    icon->setPixmap(Spotlight::IconPixmap(tint.glyph, 16, tint.icon, box->devicePixelRatioF()));
    layout->addWidget(icon, 0, Qt::AlignTop);
    text->setFont(Spotlight::Font(13, 400));
    text->setWordWrap(true);
    Spotlight::SetTextColor(text, tint.ink);
    layout->addWidget(text, 1);
    return box;
}

/// A pill with an optional leading icon (Paper: secondary action, 36 px, 13/600 text, 18 side
/// padding; 30 px rows use 12 px text).
class ActionPill final : public QAbstractButton {
public:
    ActionPill(const QString& text, QString icon_, QColor fill_, QColor ink_, QColor stroke_ = {},
               int height_ = 36)
        : icon{std::move(icon_)}, fill{fill_}, ink{ink_}, stroke{stroke_}, pill_height{height_} {
        setText(text);
        setFont(Spotlight::Font(pill_height < 36 ? 12 : 13, 600));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setFixedHeight(pill_height);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }

    QSize sizeHint() const override {
        return {fontMetrics().horizontalAdvance(text()) + 36 + (icon.isEmpty() ? 0 : 24),
                pill_height};
    }

protected:
    void showEvent(QShowEvent* event) override {
        if (Spotlight::IsBigPictureActive()) {
            const Spotlight::SettingsMetrics metrics(this);
            pill_height = metrics.Px(50, 36, 36);
            setFont(Spotlight::Font(metrics.Px(20, 14, 14), 600));
            setFixedHeight(pill_height);
            updateGeometry();
        }
        QAbstractButton::showEvent(event);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool enabled = isEnabled();
        QColor background = enabled ? fill : Spotlight::Color::Field();
        if (enabled && underMouse()) {
            background.setAlpha(std::min(255, background.alpha() + 0x14));
        }
        const QColor foreground = enabled ? ink : Spotlight::Color::TextDisabled();
        const QRectF bounds = QRectF(rect()).adjusted(1, 1, -1, -1);
        painter.setPen(Spotlight::HasKeyboardFocus(this) ? QPen(Spotlight::Color::Accent(), 2)
                       : stroke.isValid() && enabled    ? QPen(stroke, 1)
                                                        : QPen(Qt::NoPen));
        painter.setBrush(background);
        painter.drawRoundedRect(bounds, bounds.height() / 2, bounds.height() / 2);
        const int content = fontMetrics().horizontalAdvance(text()) + (icon.isEmpty() ? 0 : 24);
        int x = (width() - content) / 2;
        if (!icon.isEmpty()) {
            const qreal dpr = devicePixelRatioF();
            if (glyph_enabled != enabled || glyph.devicePixelRatio() != dpr) {
                glyph = Spotlight::IconPixmap(icon, 16, foreground, dpr);
                glyph_enabled = enabled;
            }
            painter.drawPixmap(x, (height() - 16) / 2, glyph);
            x += 24;
        }
        painter.setPen(foreground);
        painter.drawText(QRect(x, 0, width() - x, height()), Qt::AlignVCenter | Qt::AlignLeft,
                         text());
    }
    void enterEvent(QEnterEvent*) override {
        update();
    }
    void leaveEvent(QEvent*) override {
        update();
    }

private:
    QString icon;
    QColor fill;
    QColor ink;
    QColor stroke;
    int pill_height;
    QPixmap glyph;
    bool glyph_enabled = false;
};

/// Keeps a pill's enabled state and label in step with the hidden button it clicks.
class MirrorButton final : public QObject {
public:
    MirrorButton(QAbstractButton* source_, QAbstractButton* target_)
        : QObject(target_), source{source_}, target{target_} {
        source->installEventFilter(this);
        Sync();
        connect(target, &QAbstractButton::clicked, source, &QAbstractButton::click);
    }

protected:
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::EnabledChange) {
            Sync();
        }
        return false;
    }

private:
    void Sync() {
        target->setEnabled(source->isEnabled());
        if (target->text() != source->text()) {
            target->setText(source->text());
            target->updateGeometry();
        }
        target->setToolTip(source->toolTip());
    }

    QAbstractButton* source;
    QAbstractButton* target;
};

QWidget* SmallBadge(const QString& text, const QColor& fill, const QColor& ink) {
    auto* badge = new RoundedBox(fill, Qt::transparent, 11);
    badge->setFixedHeight(22);
    auto* layout = new QHBoxLayout(badge);
    layout->setContentsMargins(9, 0, 9, 0);
    auto* label = new QLabel(text);
    label->setFont(Spotlight::Font(11, 600));
    Spotlight::SetTextColor(label, ink);
    layout->addWidget(label);
    badge->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    return badge;
}

} // namespace

ConfigurePerGame::ConfigurePerGame(QWidget* parent, u64 title_id_, const std::string& file_name,
                                   std::vector<VkDeviceInfo::Record>& vk_device_records,
                                   Core::System& system_)
    : QDialog(parent), ui(std::make_unique<Ui::ConfigurePerGame>()),
      file_path(std::filesystem::path(Common::FS::ToU8String(file_name))), title_id{title_id_},
      system{system_}, devices{vk_device_records},
      builder{std::make_unique<ConfigurationShared::Builder>(this, !system_.IsPoweredOn())},
      tab_group{std::make_shared<std::vector<ConfigurationShared::Tab*>>()} {
    const auto config_file_name = title_id == 0 ? Common::FS::PathToUTF8String(file_path.filename())
                                                : fmt::format("{:016X}", title_id);
    game_config = std::make_unique<QtConfig>(config_file_name, Config::ConfigType::PerGameConfig);
    auto_preset = game_config->IsAutoGraphicsPreset();
    addons_tab = std::make_unique<ConfigurePerGameAddons>(system_, this);
    connect(addons_tab.get(), &ConfigurePerGameAddons::BrowseModsRequested, this,
            &ConfigurePerGame::BrowseModsRequested);
    audio_tab = std::make_unique<ConfigureAudio>(system_, tab_group, *builder, this);
    cpu_tab = std::make_unique<ConfigureCpu>(system_, tab_group, *builder, this);
    graphics_advanced_tab =
        std::make_unique<ConfigureGraphicsAdvanced>(system_, tab_group, *builder, this);
    graphics_extensions_tab =
        std::make_unique<ConfigureGraphicsExtensions>(system_, tab_group, *builder, this);
    graphics_tab = std::make_unique<ConfigureGraphics>(
        system_, vk_device_records, [&]() { graphics_advanced_tab->ExposeComputeOption(); },
        [](Settings::AspectRatio, Settings::ResolutionSetup) {}, tab_group, *builder, this,
        title_id);
    input_tab = std::make_unique<ConfigureInputPerGame>(system_, game_config.get(), this);
    system_tab = std::make_unique<ConfigureSystem>(system_, tab_group, *builder, this);
    applets_tab = std::make_unique<ConfigureApplets>(system_, tab_group, *builder, this);

    ui->setupUi(this);
    Spotlight::FadeInOnShow(this);

    setFocusPolicy(Qt::ClickFocus);
    setWindowTitle(tr("Game Settings"));

    addons_tab->SetTitleId(title_id);

    connect(ui->button_upload_icon, &QPushButton::clicked, this,
            &ConfigurePerGame::OnUploadNupIcon);
    connect(ui->button_detect_icon, &QPushButton::clicked, this,
            &ConfigurePerGame::OnDetectNupIcon);
    ui->button_remove_icon->setEnabled(false);
    connect(ui->button_remove_icon, &QPushButton::clicked, this,
            &ConfigurePerGame::OnRemoveCustomIcon);
    connect(ui->button_browse_iidb, &QPushButton::clicked, this,
            &ConfigurePerGame::OnBrowseIiDB);
    // Where a picked icon goes, and for NUP and NX files the editor of what the file stores.
    save_icon_locally = new QCheckBox(
        tr("Save icon for this PC only (do not modify the game file)"), ui->nup_icon_widget);
    save_icon_locally->setObjectName(QStringLiteral("saveIconLocally"));
    save_icon_locally->setToolTip(
        tr("Stores the custom icon in Lichii's artwork folder instead of rewriting the archive. "
           "Uses no extra disk space for the game file."));
    save_icon_locally->hide();
    connect(save_icon_locally, &QCheckBox::toggled, this,
            &ConfigurePerGame::UpdateIconDestinationText);
    icon_destination = new QLabel(ui->nup_icon_widget);
    icon_destination->setWordWrap(true);
    Spotlight::SetTextColor(icon_destination, Spotlight::Color::TextMuted());
    ui->nup_icon_layout->addWidget(icon_destination, 4, 0, 1, 2);
    auto* edit_in_file = new Spotlight::PillButton(tr("Edit title and icon in the file"),
                                                   QStringLiteral("archive"));
    edit_in_file->setObjectName(QStringLiteral("editInFile"));
    edit_in_file->setToolTip(tr("Saves and closes Game Settings, then opens the editor"));
    edit_in_file->hide();
    ui->nup_icon_layout->addWidget(edit_in_file, 5, 0, 1, 2);
    connect(edit_in_file, &QAbstractButton::clicked, this, [this] {
        archive_edit_requested = true;
        accept();
    });
    connect(&detect_watcher, &QFutureWatcher<DetectIconResult>::finished, this, [this] {
        if (!detect_cancel || detect_cancel->load()) {
            return;
        }
        ui->button_detect_icon->setText(tr("Detect Icon"));
        ui->button_detect_icon->setEnabled(true);
        ui->button_upload_icon->setEnabled(true);
        ui->button_browse_iidb->setEnabled(true);
        ui->display_name->setEnabled(true);
        ui->allow_online_detection->setEnabled(true);
        if (save_icon_locally != nullptr) {
            save_icon_locally->setEnabled(true);
        }
        if (artwork_detecting != nullptr) {
            artwork_detecting->hide();
        }
        auto out = detect_watcher.result();
        if (out.icon.isNull()) {
            UpdateRemoveIconButton();
            ShowArtworkProblem(out.error.empty()
                                   ? tr("Upload an image or enable online lookup.")
                                   : QString::fromStdString(out.error),
                               false);
            return;
        }
        if (artwork_problem != nullptr) {
            artwork_problem->hide();
        }
        if (!out.resolved_title.empty()) {
            ui->display_name->setText(QString::fromStdString(out.resolved_title));
        }
        StageCustomIcon(std::move(out.icon));
    });

    ui->footer->setVisible(system.IsPoweredOn());
}

void ConfigurePerGame::BuildSettings() {
    using Spotlight::AdvancedSection;
    using Spotlight::SettingsPage;
    namespace Color = Spotlight::Color;
    namespace Tints = Spotlight::SettingsColor;
    Spotlight::UseClientFrame(this);
    if (Spotlight::ClientFrame()) {
        Spotlight::RoundWindowCorners(this);
    }
    settings_page = new SettingsPage(this, true);
    ui->verticalLayout_3->setContentsMargins(0, 0, 0, 0);
    ui->verticalLayout_3->setSpacing(0);
    ui->verticalLayout_3->addWidget(settings_page);
    settings_page->SetFooter(ui->footer);
    connect(settings_page, &SettingsPage::BackRequested, this, &QDialog::accept);

    const bool initial_nup =
        loader != nullptr && loader->GetFileType() == Loader::FileType::NUP;
    const bool initial_nx =
        loader != nullptr && loader->GetFileType() == Loader::FileType::NX;
    const bool archive_icon_file =
        PerGameArtworkPolicy::IsArchiveIconFormat(initial_nup, initial_nx, kNxToolsEnabled);
    const bool is_switch_2 = Core::FindSwitch2Program(system, file, title_id, 0).has_value();
    const QString global_subtitle = tr("Only what you change here differs from global.");
    const int quick = settings_page->AddQuickCategory();
    const int graphics = settings_page->AddCategory(tr("Graphics"), global_subtitle,
                                                    QStringLiteral("monitor"), Tints::Gold());
    const int system_category = settings_page->AddCategory(
        tr("System"), global_subtitle, QStringLiteral("hard-drives"), Tints::Green());
    const int cpu = settings_page->AddCategory(tr("CPU"), global_subtitle, QStringLiteral("cpu"),
                                               Tints::Blue());
    const int audio = settings_page->AddCategory(tr("Audio"), global_subtitle,
                                                 QStringLiteral("speaker-high"), Tints::Blue());
    const int controls = settings_page->AddCategory(
        tr("Input profiles"),
        tr("Choose a saved profile for each slot. Button mapping is in global Controls."),
        QStringLiteral("game-controller"), Tints::Blue());
    const int network = settings_page->AddCategory(tr("Network"), global_subtitle,
                                                   QStringLiteral("wifi-high"), Tints::Green());
    const int applets = settings_page->AddCategory(
        tr("Applets"), global_subtitle, QStringLiteral("squares-four"), Tints::Lavender());

    const int info =
        settings_page->AddCategory(tr("Info"), tr("What Lichii knows about this game and its file"),
                                   QStringLiteral("info"), Tints::Lavender());
    artwork_category = settings_page->AddCategory(
        tr("Artwork"),
        archive_icon_file
            ? tr("How this game looks in your library. Icons can go into the game file or stay "
                 "on this PC.")
            : tr("How this game looks in your library. Stays on this PC."),
        QStringLiteral("image"), Tints::Gold());
    const int addons = settings_page->AddCategory(
        tr("Add-ons"),
        tr("Turn mods, cheats, updates and DLC on per game. Changes apply next launch."),
        QStringLiteral("puzzle-piece"), Tints::Lavender());

    settings_page->SetBuilder(quick, [this, quick, graphics] {
        Spotlight::AddQuickSettings(
            settings_page, quick, graphics_tab.get(), graphics_extensions_tab.get(),
            system_tab.get(), Settings::ResolutionScaleLockedTo1X(title_id),
            [this, graphics] { settings_page->SetTab(graphics, tr("Frame rate")); },
            [this, graphics] { settings_page->SetTab(graphics, tr("Advanced graphics")); });
    });
    const auto open_global = [this](bool profiles) {
        accept();
        if (result() == QDialog::Accepted) {
            emit GlobalSettingsRequested(profiles);
        }
    };
    auto* users = new ConfigureProfileManager(system, this);
    users->hide();
    settings_page->SetProfileWidget(users->CreateSwitcher([open_global] { open_global(true); }));
    auto* scope = settings_page->ScopeButton();
    connect(scope, &QAbstractButton::clicked, this, [this, scope, open_global] {
        Spotlight::Menu menu(scope);
        menu.AddHeading(scope->toolTip(), Spotlight::Menu::Heading::Label);
        auto* global =
            menu.addAction(Spotlight::Icon(u"globe", Color::MenuInk(), 16), tr("Global settings"));
        menu.addAction(Spotlight::Icon(u"check", Color::Accent(), 16), game_title);
        if (menu.exec(scope->mapToGlobal(QPoint(0, scope->height()))) == global) {
            open_global(false);
        }
    });
    auto* reset = settings_page->ResetButton();
    reset->setToolTip(system.IsPoweredOn() ? tr("Reset all is unavailable while emulation runs.")
                                           : tr("Remove this game's custom configuration"));
    reset->setEnabled(!system.IsPoweredOn());
    connect(reset, &QAbstractButton::clicked, this, [this] {
        SettingsCard::Message confirm(this, 470, tr("Reset game settings?"),
                                      tr("Remove the custom configuration for %1 and return to "
                                         "global settings? Other games and saves are not affected.")
                                          .arg(game_title),
                                      tr("Reset game"), tr("Cancel"));
        if (confirm.exec() != QDialog::Accepted) {
            return;
        }
        QtCommon::Game::RemoveCustomConfiguration(title_id,
                                                  Common::FS::PathToUTF8String(file_path));
        done(QDialog::Rejected);
    });
    connect(ui->display_name, &QLineEdit::textChanged, this, [this] { UpdateSpotlightIdentity(); });

    settings_page->SetBuilder(info, [this, info] {
        BuildInfoPage(info);
        auto* save = SettingsPage::Manage(tr("Open folder"));
        save->setEnabled(title_id != 0);
        connect(save, &QAbstractButton::clicked, this, &ConfigurePerGame::OpenSaveDataRequested);
        SettingsPage::AddRow(settings_page->AddSection(info, tr("Save data")),
                             tr("Save data folder"),
                             title_id != 0 ? tr("Opens the saves for the applicable profile.")
                                           : tr("Unavailable for files without a game title ID."),
                             QStringLiteral("folder-open"), Tints::Green(), save);
    });
    settings_page->SetBuilder(artwork_category, [this] { BuildArtworkPage(artwork_category); });

    auto* add_folder = new ActionPill(tr("Add folder"), QStringLiteral("folder-open"),
                                      Color::Fill(), Color::Text());
    connect(add_folder, &QAbstractButton::clicked, addons_tab.get(),
            &ConfigurePerGameAddons::InstallModFolder);
    auto* add_zip =
        new ActionPill(tr("Add ZIP"), QStringLiteral("archive"), Color::Fill(), Color::Text());
    connect(add_zip, &QAbstractButton::clicked, addons_tab.get(),
            &ConfigurePerGameAddons::InstallModZip);
    auto* browse = new ActionPill(tr("Browse the Mod Store"), QStringLiteral("storefront"),
                                  Color::Control(), Color::Text(), Color::Stroke());
    connect(browse, &QAbstractButton::clicked, this, &ConfigurePerGame::BrowseModsRequested);
    auto* mod_actions = SettingsPage::ActionBar({add_folder, add_zip, browse});
    const QString mods_chip = tr("Mods and cheats");
    const QString content_chip = tr("Updates and DLC");
    settings_page->SetAdvancedSections(
        addons, {
                    {tr("Your own files"),
                     tr("Cheats included"),
                     {QStringLiteral("addon_own")},
                     mods_chip,
                     mod_actions},
                    {tr("From the Mod Store"), {}, {QStringLiteral("addon_store")}, mods_chip},
                    {tr("Game version"), {}, {QStringLiteral("addon_version")}, content_chip},
                    {tr("Installed"),
                     tr("Use Install update or DLC… in the game's menu"),
                     {QStringLiteral("addon_content")},
                     content_chip},
                });
    settings_page->SetAdvancedBuilder(addons, [this, addons] { BuildAddons(addons); });

    settings_page->SetBuilder(controls, [this, controls] {
        auto* rows = settings_page->AddSection(controls);
        const auto& profiles = input_tab->ProfileComboBoxes();
        for (size_t index = 0; index < profiles.size(); ++index) {
            auto* source = profiles[index];
            const auto& global = Settings::values.players.GetValue(true)[index].profile_name;
            auto* control = SettingsPage::WithOverride(
                SettingsPage::BindCombo(source), [source] { return source->currentIndex() > 0; },
                [source] { SettingsPage::SetComboIndex(source, 0); },
                global.empty() ? tr("Default input") : QString::fromStdString(global));
            SettingsPage::AddRow(rows, tr("Player %1 profile").arg(index + 1), {}, {}, {}, control);
            connect(source, &QComboBox::currentIndexChanged, control,
                    [control] { SettingsPage::RefreshOverride(control); });
        }
        settings_page->AddBlock(
            controls,
            SettingsPage::Note(
                tr("If a profile no longer exists, Lichii falls back to its usual input "
                   "configuration.")),
            {});
    });

    QList<ConfigurationShared::Widget*> network_settings;
    for (auto* setting : {&Settings::values.airplane_mode, &Settings::values.block_game_network}) {
        if (auto* editor = builder->BuildWidget(setting, apply_funcs); editor && editor->Valid()) {
            editor->hide();
            network_settings.append(editor);
        }
    }
    settings_page->SetBuilder(network, [this, network, network_settings] {
        auto* rows = settings_page->AddSection(network, tr("Network"));
        for (auto* editor : network_settings) {
            SettingsPage::AddRow(rows, editor->checkbox->text(), editor->toolTip(),
                                 QStringLiteral("wifi-high"), Tints::Green(),
                                 SettingsPage::BindSetting(editor));
        }
    });

    addons_tab->hide();
    ui->gameInfo->hide();
    const auto queue_addons = [this] {
        if (std::exchange(addons_queued, true)) {
            return;
        }
        QTimer::singleShot(0, this, [this] {
            addons_queued = false;
            if (store_rows != nullptr) {
                RebuildAddons();
            }
        });
    };
    auto* addons_model = addons_tab->Model();
    connect(addons_model, &QAbstractItemModel::rowsInserted, this, queue_addons);
    connect(addons_model, &QAbstractItemModel::rowsRemoved, this, queue_addons);
    connect(addons_model, &QAbstractItemModel::modelReset, this, queue_addons);
    input_tab->hide();
    for (const auto& [category, widget, name] :
         std::initializer_list<std::tuple<int, QWidget*, QString>>{
             {system_category, system_tab.get(), tr("System")},
             {cpu, cpu_tab.get(), tr("CPU")},
             {audio, audio_tab.get(), tr("Audio")},
             {applets, applets_tab.get(), tr("Applets")},
             {graphics, graphics_tab.get(), tr("Graphics")},
             {graphics, graphics_advanced_tab.get(), tr("Advanced graphics")},
             {graphics, graphics_extensions_tab.get(), tr("Extra graphics")},
         }) {
        ConfigurationShared::UseToggles(widget);
        // A restore button moved out of its setting's row would otherwise become a row of its
        // own; the setting's row already resets it.
        for (auto* button : widget->findChildren<QPushButton*>()) {
            if (button->property("restore").toBool() &&
                qobject_cast<ConfigurationShared::Widget*>(button->parentWidget()) == nullptr) {
                button->setProperty("spotlightBound", true);
            }
        }
        settings_page->AddPage(category, widget, name);
    }

    const auto row = [](const char* key, const QString& title, const QString& description = {}) {
        QString item = QString::fromLatin1(key);
        if (!title.isEmpty()) {
            item += QLatin1Char('|') + title;
        }
        if (!description.isEmpty()) {
            item += QLatin1Char('|') + description;
        }
        return item;
    };
    const QString graphics_chip = tr("Picture");
    const QString frame_rate = tr("Frame rate");
    const QString textures = tr("Textures & video");
    const QString effects = tr("Effects");
    const QString advanced_chip = tr("Advanced graphics");
    const QString extra_chip = tr("Vulkan");
    QStringList global_only;
    for (const std::string_view label : Config::desktop_global_only_settings) {
        global_only.append(QString::fromLatin1(label.data(), static_cast<qsizetype>(label.size())));
    }
    QStringList graphics_removed = global_only;
    graphics_removed << QStringLiteral("fps_limit") << QStringLiteral("resolution_setup")
                     << QStringLiteral("bg_button") << QStringLiteral("use_optimized_vertex_buffers");
    if (!is_switch_2) {
        graphics_removed.append(QStringLiteral("nx2_frame_rate_limit"));
    }
#ifndef _WIN32
    graphics_removed.append(QStringLiteral("frame_gen_flyhigh_gpu_priority"));
#endif
    struct TitleSection {
        u64 program_id;
        QString name;
        QStringList items;
    };
    const std::array title_sections{
        TitleSection{0x0400C3F00006E000ULL,
                     tr("Mario Kart World"),
                     {row("mkw_30fps", tr("30 FPS mode")), row("mkw_60fps", tr("60 FPS mode")),
                      row("mkw_60fps_fallback", tr("Drop to 30 FPS when slow")),
                      row("mkw_dynamic_fps", tr("Dynamic FPS"), tr("Experimental"))}},
        TitleSection{0x04003F40232DE000ULL,
                     tr("Hyrule Warriors: Age of Imprisonment"),
                     {row("hyrule_30fps", tr("30 FPS mode")),
                      row("hyrule_dynamic_fps", tr("Dynamic FPS"), tr("Experimental"))}},
        TitleSection{0x04007EF01F8AE000ULL,
                     tr("Fire Emblem: Fortune's Weave"),
                     {row("fe_60fps", tr("60 FPS mode")),
                      row("fe_dynamic_fps", tr("Dynamic FPS up to 120"), tr("Experimental"))}},
        TitleSection{0x0400486024DEC000ULL,
                     tr("The Legend of Zelda: Ocarina of Time"),
                     {row("ocarina_fsr", tr("AMD FSR 3.1 upscaling")),
                      row("oot_anti_aliasing", tr("Anti-aliasing"))}},
    };
    QList<AdvancedSection> graphics_sections{
        {{},
         {},
         {QStringLiteral("preset"), QStringLiteral("resolution_setup"),
          row("scaling_filter", tr("Scaling filter")),
          row(">fsr_sharpening_slider", tr("RCAS sharpness")),
          row("anti_aliasing", tr("Anti-aliasing")), row("aspect_ratio", tr("Aspect ratio")),
          row("fullscreen_mode", tr("Fullscreen mode")),
          row("graphics_path", tr("Graphics path"), ConfigurationShared::GraphicsPathDescription()),
          row("backend", tr("Graphics API")),
          row("vulkan_device", tr("GPU"))},
         graphics_chip},
        {{},
         {},
         {row("fps_limit", tr("Max FPS"), tr("Auto follows the game")),
          row("nx2_frame_rate_limit", tr("Display refresh rate"),
              tr("Refresh rate reported to Switch 2 games, not a second FPS cap.")),
          row("frame_pacing_mode", tr("Frame pacing override"),
              tr("Overrides Max FPS on the host presenter; Auto follows Max FPS")),
          row("use_vsync", tr("VSync"))},
         frame_rate},
        {tr("Upscaling"),
         tr("On supported builds and devices"),
         {row("game_dlss_network", tr("Use the game's own DLSS")),
          row("nvidia_dlss", tr("NVIDIA DLSS")),
          row(">nvidia_dlss_quality", tr("NVIDIA DLSS quality")),
          row(">nvidia_dlss_preset", tr("NVIDIA DLSS model preset")), row("amd_fsr4", tr("FSR 4")),
          QStringLiteral(">")},
         graphics_chip},
        {tr("Frame generation"),
         {},
         {row("frame_gen", tr("Frame generation"),
              tr("Smoother motion, but controls may feel slower")),
          row(">frame_gen_type", tr("Type")),
#ifdef HAS_LSFG4
          QStringLiteral("lsfg4_model"),
#endif
          row(">frame_gen_multiplier", tr("Multiplier")),
          row(">frame_gen_target_rate", tr("Target frame rate")),
          row(">frame_gen_flow_scale_auto", tr("Auto flow scale")),
          row(">frame_gen_flow_scale", tr("Flow scale")),
          row(">frame_gen_queue_target", tr("Queue target")),
          row(">frame_gen_flyhigh_protect_hud", tr("Keep the HUD still"), tr("FlyHigh only")),
          row(">frame_gen_flyhigh_precise_motion", tr("Precise motion"), tr("FlyHigh only")),
          row(">frame_gen_flyhigh_gpu_priority", tr("GPU priority"),
              tr("FlyHigh only. Windows only"))},
         frame_rate},
    };
    for (const auto& title_section : title_sections) {
        if (title_section.program_id == title_id) {
            graphics_sections.push_back(AdvancedSection{
                title_section.name, tr("Only for this game"), title_section.items, graphics_chip});
            continue;
        }
        for (const QString& item : title_section.items) {
            graphics_removed.append(item.section(QLatin1Char('|'), 0, 0));
        }
    }
    graphics_sections += QList<AdvancedSection>{
        {{},
         {},
         {row("use_asynchronous_shaders", tr("Async shader compilation"),
              tr("Less stutter, but objects may briefly disappear.")),
          row("skip_cpu_inner_invalidation", tr("Skip CPU inner invalidation"),
              tr("Reduces CPU work but can cause games to hang.")),
          row("gpu_accuracy", tr("GPU mode"), tr("The first thing to try for missing effects")),
          row("dma_accuracy", tr("DMA accuracy")),
          row("gpu_fence_behavior", tr("GPU fence behaviour"))},
         advanced_chip},
        {tr("Shaders"),
         {},
         {row("precache_shaders", tr("Precache shaders before a game starts")),
          row("build_all_cached_shaders", tr("Build all cached shaders first")),
          row("native_async_draws", tr("Switch 2 draws with unbuilt shaders")),
          row(">native_pipeline_wait_ms", tr("Wait per frame")),
          row(">skip_unbuilt_mesh_draws", tr("Skip Switch 2 mesh draws with unbuilt shaders"))},
         advanced_chip},
        {tr("Textures and memory"),
         {},
         {row("accelerate_astc", tr("ASTC decoding")),
          row("astc_recompression", tr("ASTC recompression")),
          row("vram_usage_mode", tr("VRAM use")),
          row("max_anisotropy", tr("Anisotropic filtering"))},
         textures},
        {tr("Video"),
         {},
         {row("nvdec_emulation", tr("Video decoding (NVDEC)")),
          row("use_video_framerate", tr("Match video playback frame rate"))},
         textures},
        {tr("Sync and pacing"),
         {},
         {row("sync_memory_operations", tr("Sync memory operations")),
          row("use_reactive_flushing", tr("Reactive flushing")),
          row("enable_buffer_history", tr("Buffer history")),
          row("enable_compute_pipelines", tr("Compute pipelines"), tr("Intel GPUs only"))},
         advanced_chip},
        {tr("Performance"),
         {},
         {row("force_max_clock", tr("Force maximum GPU clocks"), tr("Vulkan")),
          row("render_thread", tr("Render thread"),
              tr("Splits Vulkan recording onto a separate core"))},
         advanced_chip},
        {tr("Hacks"),
         tr("Changing these from their default may cause issues"),
         {row("fix_bloom_effects", tr("Fix bloom effects")),
          row("gpu_unswizzle_enabled", tr("GPU unswizzle")),
          row("pin_gpu_threads", tr("Pin GPU threads to their own cores"))},
         advanced_chip},
        {tr("HDR"),
         {},
         {row("hdr_mode", tr("HDR output")), row(">hdr_swapchain", tr("HDR format")),
          row(">hdr_reference_white", tr("Reference white")),
          row(">hdr_peak_luminance", tr("Peak brightness"))},
         effects},
        {tr("Post-processing"),
         {},
         {row("post_shader_enabled", tr("Post-processing effects"))},
         effects},
        {tr("Vulkan extensions"),
         {},
         {row("dyna_state", tr("Extended dynamic state")), row("mesh_shaders", tr("Mesh shaders")),
          row("sample_shading_fraction", tr("Sample shading"))},
         extra_chip},
    };
    settings_page->SetAdvancedSections(graphics, std::move(graphics_sections), graphics_removed);
    settings_page->SetAdvancedBuilder(graphics, [this, graphics] {
        AddPresetRow(graphics);
        Spotlight::AddPictureAndFpsRows(settings_page, graphics, graphics_tab.get(),
                                        Settings::ResolutionScaleLockedTo1X(title_id));
#ifdef HAS_LSFG4
        Lsfg4Panel::AddToSettings(settings_page, graphics, graphics_tab.get(), system.IsPoweredOn());
#endif
    });

    settings_page->SetAdvancedSections(
        system_category,
        {
            {tr("System"),
             tr("Pick a compatible language and region if a game starts in the wrong locale"),
             {row("use_docked_mode", tr("Console mode")), row("language_index", tr("Language")),
              row("region_index", tr("Region")), row("time_zone_index", tr("Time zone")),
              row("custom_rtc", tr("Custom RTC date")), row("rng_seed", tr("RNG seed")),
              row("fast_cpu_time", tr("CPU clocks")), QStringLiteral("nextendo_cpu_clock_note"),
              row("fast_gpu_time", tr("GPU clocks"))},
             tr("Console")},
            {{},
             {},
             {row("use_multi_core", tr("Multicore CPU emulation")),
              row("memory_layout_mode", tr("Memory layout")), QStringLiteral("use_speed_limit"),
              row(">speed_limit", tr("Limit speed percent")),
              row("slow_speed_limit", tr("Slow speed")),
              row("turbo_speed_limit", tr("Turbo speed")),
              row("sync_core_speed", tr("Synchronize core speed")),
              QStringLiteral("nextendo_sync_core_note")},
             tr("Core")},
        });
    // As at boot: without a catalogue a Switch 1 title stays locked until the download decides.
    const auto nextendo_catalog = Common::Nextendo::LoadCachedGameCatalog();
    if (Common::Nextendo::OnlinePlayActive() &&
        ((!nextendo_catalog && (title_id >> 56) != 0x04) ||
         Common::Nextendo::IsTitleSupported(
             nextendo_catalog.value_or(Common::Nextendo::GameCatalog{}), title_id))) {
        const auto note = ConfigureNetwork::ClockOverrideNote();
        settings_page->AddAdvancedNote(system_category, QStringLiteral("nextendo_cpu_clock_note"),
                                       note);
        settings_page->AddAdvancedNote(system_category, QStringLiteral("nextendo_sync_core_note"),
                                       note);
    }
    if (auto* accuracy = SettingsPage::Editor(cpu_tab.get(), Settings::values.cpu_accuracy);
        accuracy != nullptr && accuracy->combobox != nullptr) {
        auto* combo = accuracy->combobox;
        const int debugging = combo->findData(static_cast<u32>(Settings::CpuAccuracy::Debugging));
        if (debugging != -1 && debugging != combo->currentIndex()) {
            combo->removeItem(debugging);
        }
    }
    settings_page->SetAdvancedSections(
        cpu,
        {{tr("CPU"),
          {},
          {row("cpu_backend", tr("Backend"), tr("Hypervisor requires multicore.")),
           row("cpu_accuracy", tr("Accuracy")),
           row("cpu_ticks", tr("Custom CPU ticks"), tr("77–65535")),
#ifdef ARCHITECTURE_x86_64
           row("static_cpu", tr("Compile CPU code at startup"),
               tr("For 64-bit games with shared multicore Dynarmic. Uses more time and memory at startup.")),
#endif
           row("yield_backoff", tr("Back off spinning threads"),
               tr("Gives the host CPU core away when a guest thread spins on empty yields"))}}},
        global_only);
    settings_page->SetAdvancedSections(
        audio,
        {{tr("Audio"),
          tr("The output engine determines the device list"),
          {row("output_engine", tr("Output engine")), row("output_device", tr("Output device")),
           row("input_device", tr("Input device")), row("volume", tr("Volume"))}}},
        global_only);
    settings_page->SetAdvancedSections(
        applets,
        {{tr("Applet mode preference"),
          tr("Real applets need their firmware files"),
          {QStringLiteral("controller_applet_mode"), QStringLiteral("error_applet_mode"),
           QStringLiteral("player_select_applet_mode"), QStringLiteral("swkbd_applet_mode"),
           QStringLiteral("mii_edit_applet_mode"), QStringLiteral("web_applet_mode"),
           QStringLiteral("offline_web_applet_mode"), QStringLiteral("photo_viewer_applet_mode"),
           QStringLiteral("cabinet_applet_mode"), QStringLiteral("enable_overlay")}}},
        {QStringLiteral("data_erase_applet_mode"), QStringLiteral("net_connect_applet_mode"),
         QStringLiteral("shop_applet_mode"), QStringLiteral("login_share_applet_mode"),
         QStringLiteral("wifi_web_auth_applet_mode"), QStringLiteral("my_page_applet_mode")});

    QHash<u32, ConfigurationShared::Widget*> editors;
    for (auto* editor : findChildren<ConfigurationShared::Widget*>()) {
        if (editor->Valid() && editor->restore_button != nullptr) {
            editors.insert(editor->SettingId(), editor);
        }
    }
    const auto update_count = [this, editors] {
        int count = 0;
        for (const auto& entry : Settings::values.linkage.by_category) {
            for (const auto* setting : entry.second) {
                const auto* editor = editors.value(setting->Id());
                if (editor ? editor->property("custom").toBool()
                           : setting->Switchable() && !setting->UsingGlobal()) {
                    ++count;
                }
            }
        }
        settings_page->ScopeButton()->setToolTip(
            count == 0 ? tr("Uses your global settings.")
            : count == 1
                ? tr("Uses your global settings, except 1 change. Presets never overwrite these.")
                : tr("Uses your global settings, except %n changes. Presets never overwrite these.",
                     nullptr, count));
    };
    for (auto* editor : editors) {
        SettingsPage::WatchOverride(editor, settings_page->ScopeButton(), update_count);
    }
    update_count();
    settings_page->SetCategory(quick);
    ConfigurationShared::FitSettingsToScreen(this);
}

void ConfigurePerGame::BuildInfoPage(int category) {
    using Spotlight::SettingsPage;
    namespace Color = Spotlight::Color;
    auto* page = new QWidget;
    page->setProperty("spotlightTransparent", true);
    const bool bp = Spotlight::IsBigPictureActive();
    const Spotlight::SettingsMetrics metrics(this);
    auto* layout = new QBoxLayout(metrics.Phone() ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight,
                                  page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(bp ? metrics.Px(28, 18, 14) : 16);
    info_image = new QLabel;
    const int side = bp ? metrics.Px(180, 128, 150) : 132;
    info_image->setFixedSize(side, side);
    layout->addWidget(info_image, 0, Qt::AlignTop);
    auto* card = bp ? new QWidget : new RoundedBox(Color::FillFaint(), Color::StrokeSubtle(), 18);
    auto* rows = new QVBoxLayout(card);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(0);
    if (bp) {
        card->setProperty("spotlightTransparent", true);
        rows->setSpacing(metrics.Px(14, 10, 10));
    }
    const QString type = ui->display_format->text();
    const bool archive = is_nup_file || icon_in_file;
    const QString format = is_nup_file ? tr("NUP archive")
                           : archive   ? tr("NX archive")
                           : type.isEmpty() ? QString{}
                                            : tr("%1 file").arg(type);
    const QString name = original_title.empty() ? ui->display_name->text()
                                                : QString::fromStdString(original_title);
    const std::initializer_list<std::pair<QString, QString>> entries{
        {tr("Name"), name},
        {tr("Title ID"), title_id == 0 ? QString{} : ui->display_title_id->text()},
        {tr("Filename"), ui->display_filename->text()},
        {tr("Format"), format},
        {tr("Version"), ui->display_version->text()},
        {tr("Size"), ui->display_size->text()},
        {tr("Developer"), ui->display_developer->text()},
    };
    for (const auto& [label, value] : entries) {
        if (value.isEmpty()) {
            continue;
        }
        if (bp) {
            auto* field = new QVBoxLayout;
            field->setSpacing(2);
            field->addWidget(SettingsPage::Text(label, metrics.Px(17, 12, 12), 500, true));
            auto* text = SettingsPage::Text(value, metrics.Px(23, 15, 15), 500);
            text->setTextInteractionFlags(Qt::TextSelectableByMouse);
            text->setWordWrap(true);
            text->setMinimumWidth(0);
            text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            field->addWidget(text);
            rows->addLayout(field);
            continue;
        }
        if (rows->count() > 0) {
            auto* divider = new QWidget;
            divider->setProperty("spotlightTransparent", true);
            auto* divider_layout = new QHBoxLayout(divider);
            divider_layout->setContentsMargins(18, 0, 18, 0);
            auto* line = new RoundedBox(Spotlight::Color::Divider(), Qt::transparent, 0);
            line->setFixedHeight(1);
            divider_layout->addWidget(line);
            rows->addWidget(divider);
        }
        auto* row = new QWidget;
        row->setProperty("spotlightTransparent", true);
        row->setMinimumHeight(46);
        auto* row_layout = new QHBoxLayout(row);
        row_layout->setContentsMargins(18, 0, 18, 0);
        row_layout->setSpacing(12);
        auto* key = SettingsPage::Text(label, 13, 500, true);
        key->setFixedWidth(130);
        row_layout->addWidget(key);
        auto* text = SettingsPage::Text(value, 14, 500);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        row_layout->addWidget(text, 1);
        if (label == tr("Format") && !type.isEmpty()) {
            row_layout->addWidget(
                archive ? SmallBadge(type,
                                     Spotlight::Color::WithAlpha(Spotlight::Color::Purple(), 0x2e),
                                     Spotlight::Color::Purple())
                        : SmallBadge(type, Color::Control(), Color::Text()));
        }
        rows->addWidget(row);
    }
    layout->addWidget(card, 1, Qt::AlignTop);
    if (bp) {
        auto* group = settings_page->AddSection(category, tr("Info and file"));
        const int pad = metrics.Px(18, 12, 12);
        layout->setContentsMargins(pad, pad, pad, pad);
        group->addWidget(page);
    } else {
        settings_page->AddBlock(category, page, tr("Info and file"));
    }
    UpdateIconPreview(shown_icon);
}

void ConfigurePerGame::BuildArtworkPage(int category) {
    using Spotlight::SettingsPage;
    namespace Color = Spotlight::Color;
    auto* page = new QWidget;
    page->setProperty("spotlightTransparent", true);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(18);
    const bool bp = Spotlight::IsBigPictureActive();
    const Spotlight::SettingsMetrics metrics(this);
    auto* top = new QBoxLayout(metrics.Phone() ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    top->setSpacing(18);
    artwork_image = new QLabel;
    const int side_length = bp ? metrics.Px(270, 180, 150) : 180;
    artwork_image->setFixedSize(side_length, side_length);
    top->addWidget(artwork_image, 0, Qt::AlignTop);
    auto* side = new QVBoxLayout;
    side->setSpacing(18);
    auto* name_block = new QVBoxLayout;
    name_block->setSpacing(8);
    name_block->addWidget(SettingsPage::Text(tr("Name"), bp ? metrics.Px(21, 14, 13) : 13, 600, true));
    auto* name_row = new QHBoxLayout;
    name_row->setSpacing(8);
    ui->display_name->setFixedHeight(bp ? metrics.Px(54, 38, 42) : 40);
    if (bp) {
        ui->display_name->setStyleSheet(QStringLiteral("QLineEdit { font-size:%1px; }")
                                            .arg(metrics.Px(20, 14, 14)));
    }
    ui->display_name->setFont(Spotlight::Font(14, 500));
    name_row->addWidget(ui->display_name, 1);
    auto* restore_name = new Spotlight::CircleButton(QStringLiteral("arrow-counter-clockwise"), 38);
    restore_name->setToolTip(tr("Use the name from the game file"));
    restore_name->setAccessibleName(restore_name->toolTip());
    restore_name->setFocusPolicy(Qt::StrongFocus);
    restore_name->setEnabled(title_id != 0);
    connect(restore_name, &QAbstractButton::clicked, ui->display_name, &QLineEdit::clear);
    name_row->addWidget(restore_name);
    name_block->addLayout(name_row);
    auto* name_hint =
        SettingsPage::Text(tr("Clear the custom name to use the name from the game file."), 12, 400);
    Spotlight::SetTextColor(name_hint, Color::TextMuted());
    if (bp) {
        name_hint->setFont(Spotlight::Font(metrics.Px(17, 12, 12)));
    }
    name_hint->setWordWrap(true);
    name_block->addWidget(name_hint);
    side->addLayout(name_block);

    const QColor fill = Color::Fill();
    const auto mirror = [](QAbstractButton* source, const QString& icon, const QColor& tint_fill,
                           const QColor& ink) {
        auto* pill = new ActionPill(source->text(), icon, tint_fill, ink);
        new MirrorButton(source, pill);
        return pill;
    };
    auto* icon_controls = new QWidget;
    icon_controls->setProperty("spotlightTransparent", true);
    icon_controls->setVisible(title_id != 0);
    auto* icon_layout = new QVBoxLayout(icon_controls);
    icon_layout->setContentsMargins(0, 0, 0, 0);
    icon_layout->setSpacing(18);
    auto* detect_row = new QHBoxLayout;
    detect_row->setSpacing(12);
    detect_row->addWidget(
        mirror(ui->button_detect_icon, QStringLiteral("magnifying-glass"), fill, Color::Text()));
    ui->allow_online_detection->setFont(Spotlight::Font(14, 500));
    detect_row->addWidget(ui->allow_online_detection);
    detect_row->addStretch();
    icon_layout->addLayout(detect_row);
    auto* actions = new QBoxLayout(metrics.Phone() ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    actions->setSpacing(8);
    actions->addWidget(
        mirror(ui->button_upload_icon, QStringLiteral("image"), fill, Color::Text()));
    actions->addWidget(
        mirror(ui->button_browse_iidb, QStringLiteral("magnifying-glass"), fill, Color::Text()));
    actions->addWidget(mirror(ui->button_remove_icon, QStringLiteral("trash"),
                              Spotlight::Color::WithAlpha(Spotlight::Color::Destructive(), 0x1f),
                              Color::AccentLight()));
    actions->addStretch();
    icon_layout->addLayout(actions);
    if (save_icon_locally != nullptr) {
        save_icon_locally->setFont(Spotlight::Font(14, 500));
        icon_layout->addWidget(save_icon_locally, 0, Qt::AlignLeft);
    }
    if (auto* edit_in_file = findChild<QWidget*>(QStringLiteral("editInFile"))) {
        icon_layout->addWidget(edit_in_file, 0, Qt::AlignLeft);
    }
    side->addWidget(icon_controls);
    top->addLayout(side, 1);
    layout->addLayout(top);

    auto* detecting = new QLabel(
        tr("Lichii is looking for an icon. Wait for detection before closing Game Settings."));
    artwork_detecting = NoteStrip(detecting, NoteKind::Info);
    artwork_detecting->setVisible(detect_watcher.isRunning());
    layout->addWidget(artwork_detecting);
    artwork_problem = new QWidget;
    artwork_problem->setProperty("spotlightTransparent", true);
    auto* problem_layout = new QVBoxLayout(artwork_problem);
    problem_layout->setContentsMargins(0, 0, 0, 0);
    problem_layout->setSpacing(0);
    artwork_problem_text = new QLabel(artwork_problem);
    artwork_problem_text->hide();
    artwork_problem->hide();
    layout->addWidget(artwork_problem);
    layout->addWidget(NoteStrip(icon_destination, NoteKind::Info));
    if (title_id != 0) {
        AddBannerBlock(layout);
    }
    layout->addStretch(1);
    settings_page->AddBlock(category, page, tr("Artwork"));
    UpdateIconPreview(shown_icon);
}

QString ConfigurePerGame::ArtworkTitle() const {
    if (const QString name = ui->display_name->text().simplified(); !name.isEmpty()) {
        return name;
    }
    if (!original_title.empty()) {
        return QString::fromStdString(original_title);
    }
    return QString::fromStdString(Common::FS::PathToUTF8String(file_path.stem()));
}

void ConfigurePerGame::AddBannerBlock(QVBoxLayout* layout) {
    using Spotlight::SettingsPage;
    namespace Color = Spotlight::Color;
    auto* block = new QVBoxLayout;
    block->setSpacing(8);
    block->addWidget(SettingsPage::Text(tr("Banner"), 13, 600, true));
    banner_image = new QLabel;
    const Spotlight::SettingsMetrics metrics(this);
    banner_image->setFixedSize(metrics.Phone() ? QSize(290, 90) : BannerPreviewSize);
    block->addWidget(banner_image);
    banner_source = SettingsPage::Text({}, 12, 400);
    Spotlight::SetTextColor(banner_source, Color::TextMuted());
    banner_source->setWordWrap(true);
    block->addWidget(banner_source);

    const QColor fill = Color::Fill();
    auto* choose = new ActionPill(tr("Choose image"), QStringLiteral("image"), fill, Color::Text());
    auto* match =
        new ActionPill(tr("Change match"), QStringLiteral("magnifying-glass"), fill, Color::Text());
    banner_reset = new ActionPill(tr("Use automatic"), QStringLiteral("arrow-counter-clockwise"),
                                  fill, Color::Text());
    auto* actions = new QBoxLayout(metrics.Phone() ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    actions->setSpacing(8);
    actions->addWidget(choose);
    actions->addWidget(match);
    actions->addWidget(banner_reset);
    actions->addStretch();
    block->addLayout(actions);
    layout->addLayout(block);

    auto& art = Spotlight::HeroArt::Instance();
    connect(choose, &QAbstractButton::clicked, this, [this] {
        const QString selected = QtCommon::Frontend::GetOpenFileName(
            tr("Select Banner"), QStandardPaths::writableLocation(QStandardPaths::PicturesLocation),
            tr("Images (*.png *.jpg *.jpeg *.bmp *.webp);;All Files (*)"));
        if (selected.isEmpty()) {
            return;
        }
        const QImage image = ReadIconFile(selected);
        if (image.isNull() ||
            !Spotlight::HeroArt::Instance().SetCustom(title_id, ArtworkTitle(), image)) {
            QMessageBox::warning(this, tr("Invalid Image"),
                                 tr("Select a PNG, JPEG, BMP or WebP image up to 8 MiB, "
                                    "8192 pixels per side and 16 megapixels."));
            return;
        }
        UpdateBannerPreview();
    });
    connect(match, &QAbstractButton::clicked, this, [this] {
        const int game_id =
            SteamGridDb::ChooseGame(this, ArtworkTitle(), SteamGridDb::ChosenGame(title_id));
        if (game_id >= 0) {
            Spotlight::HeroArt::Instance().SetChosenGame(title_id, ArtworkTitle(), game_id);
            UpdateBannerPreview();
        }
    });
    connect(banner_reset, &QAbstractButton::clicked, this, [this] {
        Spotlight::HeroArt::Instance().Reset(title_id, ArtworkTitle());
        UpdateBannerPreview();
    });
    connect(&art, &Spotlight::HeroArt::Ready, this, [this](u64 program_id) {
        if (program_id == title_id) {
            UpdateBannerPreview();
        }
    });
    art.Request(title_id, ArtworkTitle());
    UpdateBannerPreview();
}

void ConfigurePerGame::UpdateBannerPreview() {
    if (banner_image == nullptr) {
        return;
    }
    namespace Color = Spotlight::Color;
    auto& art = Spotlight::HeroArt::Instance();
    const QImage image = art.Image(title_id);
    const qreal dpr = banner_image->devicePixelRatioF();
    QPixmap pixmap(banner_image->size() * dpr);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);
    {
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing);
        const QRectF bounds(QPointF(0, 0), QSizeF(banner_image->size()));
        QPainterPath clip;
        clip.addRoundedRect(bounds, 12, 12);
        painter.setClipPath(clip);
        painter.fillRect(bounds, Color::Field());
        if (image.isNull()) {
            painter.setPen(Color::TextMuted());
            painter.setFont(Spotlight::Font(12, 500));
            painter.drawText(bounds, Qt::AlignCenter, tr("No banner"));
        } else {
            Spotlight::HeroArt::Paint(painter, bounds, image, Color::Field());
        }
    }
    banner_image->setPixmap(pixmap);
    const bool custom = art.HasCustom(title_id);
    const bool chosen = SteamGridDb::ChosenGame(title_id) > 0;
    QString source;
    if (custom) {
        source = tr("Your image.");
    } else if (!image.isNull()) {
        source = chosen ? tr("Downloaded automatically, for the SteamGridDB game you chose.")
                        : tr("Downloaded automatically.");
    } else if (!UISettings::values.steamgriddb_auto_art.GetValue()) {
        source = tr("Automatic artwork is off: turn it on in Settings, Library, Advanced.");
    } else if (art.IsPending(title_id)) {
        source = tr("Looking for a banner…");
    } else {
        source = tr("No banner found. Choose another match or an image of your own.");
    }
    banner_source->setText(source);
    banner_reset->setEnabled(custom || chosen);
}

void ConfigurePerGame::ShowArtworkProblem(const QString& text, bool error) {
    if (artwork_problem == nullptr) {
        QMessageBox::warning(this, tr("Game Artwork"), text);
        return;
    }
    auto* layout = artwork_problem->layout();
    while (auto* item = layout->takeAt(0)) {
        if (auto* widget = item->widget(); widget != nullptr && widget != artwork_problem_text) {
            widget->deleteLater();
        }
        delete item;
    }
    artwork_problem_text->setText(text);
    layout->addWidget(NoteStrip(artwork_problem_text, error ? NoteKind::Error : NoteKind::Warning));
    artwork_problem_text->show();
    artwork_problem->show();
    settings_page->SetCategory(artwork_category);
}

void ConfigurePerGame::AddPresetRow(int category) {
    using Spotlight::SettingsPage;
    const auto& values = Settings::values;
    auto* gfx = graphics_tab.get();
    const std::array editors{
        SettingsPage::Editor(gfx, values.resolution_setup),
        SettingsPage::Editor(gfx, values.scaling_filter),
        SettingsPage::Editor(gfx, values.anti_aliasing),
        SettingsPage::Editor(gfx, values.frame_gen),
    };
    if (std::ranges::any_of(editors, [](const auto* editor) {
            return editor == nullptr || editor->restore_button == nullptr;
        }) ||
        !editors[0]->combobox || !editors[1]->combobox || !editors[2]->combobox ||
        !editors[3]->checkbox) {
        return;
    }
    auto* resolution = editors[0]->combobox;
    auto* filter = editors[1]->combobox;
    auto* aa = editors[2]->combobox;
    auto* frame_generation = editors[3]->checkbox;
    const auto suggested_tier = [this] {
        const int index = Settings::values.vulkan_device.GetValue();
        if (index < 0 || std::cmp_greater_equal(index, devices.size())) {
            return 0;
        }
        return Spotlight::SuggestedPresetTier(QString::fromStdString(devices[index].name),
                                              devices[index].fsr4_capable);
    };

    auto* choices = new QComboBox(this);
    choices->hide();
    choices->addItems({{}, tr("Auto"), tr("Low"), tr("Mid"), tr("High")});
    auto* summary = settings_page->AddAdvancedRow(
        category, QStringLiteral("preset"), tr("Graphics preset"),
        tr("Global clears resolution, scaling filter, anti-aliasing and frame generation "
           "overrides."),
        SettingsPage::BindCombo(choices, tr("Custom")));
    if (summary == nullptr) {
        return;
    }
    const auto sync = [this, editors, resolution, filter, aa, frame_generation, suggested_tier,
                       choices] {
        if (applying_preset) {
            return;
        }
        const auto& global_values = Settings::values;
        const int global = Spotlight::PerformancePresetIndex({
            global_values.resolution_setup.GetValue(true),
            global_values.scaling_filter.GetValue(true),
            global_values.anti_aliasing.GetValue(true),
            global_values.frame_gen.GetValue(true),
        });
        const QStringList tiers{tr("Low"), tr("Mid"), tr("High")};
        choices->setItemText(0, tr("Global (%1)").arg(global == -1 ? tr("Custom") : tiers[global]));
        if (std::ranges::none_of(editors, [](const auto* editor) {
                return editor->property("custom").toBool();
            })) {
            auto_preset = false;
            choices->setCurrentIndex(0);
            return;
        }
        const int tier = Spotlight::PerformancePresetIndex({
            static_cast<Settings::ResolutionSetup>(resolution->currentData().toUInt()),
            static_cast<Settings::ScalingFilter>(filter->currentData().toUInt()),
            static_cast<Settings::AntiAliasing>(aa->currentData().toUInt()),
            frame_generation->isChecked(),
        });
        auto_preset = auto_preset && tier == suggested_tier() &&
                      std::ranges::all_of(editors, [](const auto* editor) {
                          return editor->property("custom").toBool();
                      });
        choices->setCurrentIndex(tier == -1 ? -1 : auto_preset ? 1 : tier + 2);
    };
    connect(choices, &QComboBox::activated, this,
            [this, editors, resolution, filter, aa, frame_generation, suggested_tier,
             sync](int selection) {
                {
                    const QScopedValueRollback applying(applying_preset, true);
                    auto_preset = selection == 1;
                    if (selection == 0) {
                        for (auto* editor : editors) {
                            if (editor->property("custom").toBool()) {
                                editor->restore_button->click();
                            }
                        }
                    } else {
                        const auto& preset = Spotlight::PerformancePresets[
                            auto_preset ? suggested_tier() : selection - 2];
                        SettingsPage::SetComboIndex(
                            resolution, resolution->findData(static_cast<u32>(preset.resolution)));
                        SettingsPage::SetComboIndex(
                            filter, filter->findData(static_cast<u32>(preset.filter)));
                        SettingsPage::SetComboIndex(
                            aa, aa->findData(static_cast<u32>(preset.anti_aliasing)));
                        if (frame_generation->isChecked() == preset.frame_generation) {
                            frame_generation->click();
                        }
                        frame_generation->click();
                    }
                }
                sync();
            });
    for (auto* editor : editors) {
        SettingsPage::WatchOverride(editor, summary, sync);
    }
    for (auto* combo : {resolution, filter, aa}) {
        connect(combo, &QComboBox::currentIndexChanged, summary, sync);
    }
    connect(frame_generation, &QCheckBox::toggled, summary, sync);
    sync();
}

void ConfigurePerGame::BuildAddons(int category) {
    using Spotlight::SettingsPage;
    namespace Color = Spotlight::Color;
    if (store_rows != nullptr) {
        return;
    }
    update_summary = new QLabel;
    auto* version_pill = new RoundedBox(Color::Control(), Qt::transparent, 11);
    version_pill->setFixedHeight(22);
    auto* pill_layout = new QHBoxLayout(version_pill);
    pill_layout->setContentsMargins(9, 0, 9, 0);
    update_summary->setFont(Spotlight::Font(11, 600));
    Spotlight::SetTextColor(update_summary, Color::Text());
    pill_layout->addWidget(update_summary);
    const QString name = original_title.empty() ? ui->display_name->text()
                                                : QString::fromStdString(original_title);
    settings_page->AddAdvancedRow(category, QStringLiteral("addon_version"), name,
                                  tr("Currently detected version"), version_pill);

    const auto add_rows = [this, category](const QString& key, const QString& search_text) {
        auto* holder = new QWidget;
        holder->setObjectName(QStringLiteral("addonRows"));
        holder->setProperty("spotlightTransparent", true);
        auto* rows = new QVBoxLayout(holder);
        rows->setContentsMargins(0, 0, 0, 0);
        rows->setSpacing(0);
        settings_page->AddAdvancedWidget(category, key, holder, search_text);
        return rows;
    };
    own_rows = add_rows(QStringLiteral("addon_own"), tr("Your own files"));
    store_rows = add_rows(QStringLiteral("addon_store"), tr("From the Mod Store"));
    content_rows = add_rows(QStringLiteral("addon_content"), tr("Updates and DLC"));
    UpdateSpotlightIdentity();
    RebuildAddons();
}

void ConfigurePerGame::RebuildAddons() {
    using Spotlight::SettingsPage;
    namespace Color = Spotlight::Color;
    namespace Tints = Spotlight::SettingsColor;
    for (auto* rows : {store_rows, own_rows, content_rows}) {
        while (auto* item = rows->takeAt(0)) {
            item->widget()->hide();
            item->widget()->deleteLater();
            delete item;
        }
    }

    QHash<QString, ModStore::InstalledMod> store;
    const QString load_dir = QDir(QString::fromStdString(Common::FS::GetEdenPathString(
                                      Common::FS::EdenPath::LoadDir)))
                                 .absolutePath();
    for (auto& mod : ModStore::ReadInstalledMods(
             load_dir, QString::fromStdString(fmt::format("{:016X}", title_id)))) {
        store.insert(mod.id, std::move(mod));
    }

    const auto add_row = [](QVBoxLayout* rows, QWidget* leading, const QString& title,
                            const QString& detail, QWidget* trailing) {
        if (rows->count() > 0) {
            auto* divider = new QWidget;
            divider->setProperty("spotlightTransparent", true);
            auto* divider_layout = new QHBoxLayout(divider);
            divider_layout->setContentsMargins(18, 0, 18, 0);
            auto* line = new RoundedBox(Spotlight::Color::Divider(), Qt::transparent, 0);
            line->setFixedHeight(1);
            divider_layout->addWidget(line);
            rows->addWidget(divider);
        }
        auto* row = new QWidget;
        row->setObjectName(QStringLiteral("settingsRow"));
        row->setProperty("spotlightTransparent", true);
        row->setProperty("searchText", QString(title + QLatin1Char('\n') + detail));
        row->setMinimumHeight(56);
        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(14, 8, 16, 8);
        layout->setSpacing(12);
        if (leading != nullptr) {
            layout->addWidget(leading, 0, Qt::AlignVCenter);
        }
        auto* copy = new QVBoxLayout;
        copy->setSpacing(2);
        copy->addWidget(SettingsPage::ElidingText(title, 14, 600));
        if (!detail.isEmpty()) {
            copy->addWidget(SettingsPage::ElidingText(detail, 12, 400, true, Qt::ElideMiddle));
        }
        layout->addLayout(copy, 1);
        layout->addWidget(trailing, 0, Qt::AlignVCenter);
        rows->addWidget(row);
    };
    const auto add_empty = [](QVBoxLayout* rows, const QString& title, const QString& text) {
        auto* empty = new QWidget;
        empty->setObjectName(QStringLiteral("settingsRow"));
        empty->setProperty("spotlightTransparent", true);
        empty->setProperty("searchText", QString(title + QLatin1Char('\n') + text));
        auto* layout = new QVBoxLayout(empty);
        layout->setContentsMargins(16, 16, 16, 16);
        layout->setSpacing(12);
        auto* heading = new QLabel(title);
        heading->setFont(Spotlight::DisplayFont(18));
        heading->setWordWrap(true);
        Spotlight::SetTextColor(heading, Color::Text());
        layout->addWidget(heading);
        layout->addWidget(NoteStrip(new QLabel(text), NoteKind::Info));
        rows->addWidget(empty);
    };

    auto* model = addons_tab->Model();
    int store_count = 0;
    int own_count = 0;
    for (int row = 0; row < model->rowCount(); ++row) {
        QStandardItem* const item = model->item(row, 0);
        const QString version = model->item(row, 1) ? model->item(row, 1)->text() : QString{};
        const QString location =
            item->data(ConfigurePerGameAddons::PATCH_LOCATION).toString();
        const auto type =
            static_cast<FileSys::PatchType>(item->data(ConfigurePerGameAddons::PATCH_TYPE).toInt());

        Spotlight::ToggleSwitch* toggle = nullptr;
        if (item->isCheckable()) {
            toggle = new Spotlight::ToggleSwitch;
            toggle->setChecked(item->checkState() == Qt::Checked);
            toggle->setAccessibleName(item->text());
            connect(toggle, &QAbstractButton::toggled, this, [item](bool on) {
                item->setCheckState(on ? Qt::Checked : Qt::Unchecked);
            });
            connect(model, &QStandardItemModel::itemChanged, toggle,
                    [item, toggle](QStandardItem* changed) {
                        if (changed == item) {
                            const QSignalBlocker blocker(toggle);
                            toggle->setChecked(item->checkState() == Qt::Checked);
                        }
                    });
        }

        if (type != FileSys::PatchType::Mod) {
            const bool embedded = !item->isCheckable() && type == FileSys::PatchType::Update;
            const QString title = item->text();
            const QString detail =
                embedded ? (version.isEmpty() ? item->toolTip()
                                               : tr("%1 · %2").arg(version, item->toolTip()))
                : type == FileSys::PatchType::DLC
                    ? tr("Installed")
                    : (version.isEmpty() ? item->toolTip() : version);
            QWidget* control = toggle;
            if (embedded) {
                control = SmallBadge(tr("Embedded"), Color::Control(), Color::Text());
            }
            SettingsPage::AddRow(content_rows, title, detail,
                                 embedded ? QStringLiteral("archive")
                                 : type == FileSys::PatchType::DLC
                                     ? QStringLiteral("puzzle-piece")
                                     : QStringLiteral("arrow-circle-up"),
                                 Tints::Lavender(), control, item->toolTip());
            continue;
        }

        auto* trailing = new QWidget;
        trailing->setProperty("spotlightTransparent", true);
        auto* trailing_layout = new QHBoxLayout(trailing);
        trailing_layout->setContentsMargins(0, 0, 0, 0);
        trailing_layout->setSpacing(10);
        auto* leading = new QWidget;
        leading->setProperty("spotlightTransparent", true);
        auto* leading_layout = new QHBoxLayout(leading);
        leading_layout->setContentsMargins(0, 0, 0, 0);
        leading_layout->setSpacing(12);
        if (toggle != nullptr) {
            leading_layout->addWidget(toggle);
        }
        const auto found = store.constFind(item->text());
        const bool from_store = found != store.cend();
        if (from_store) {
            if (found->verified == false) {
                trailing_layout->addWidget(
                    SmallBadge(tr("Unverified"),
                               Spotlight::Color::WithAlpha(Spotlight::Color::Warning(), 0x2e),
                               Spotlight::Color::Warning()));
            }
            if (found->update_available == true) {
                auto* update =
                    new ActionPill(tr("Update"), {}, Color::Control(), Color::Text(), {}, 30);
                connect(update, &QAbstractButton::clicked, this,
                        &ConfigurePerGame::BrowseModsRequested);
                trailing_layout->addWidget(update);
            }
            auto* tile = new RoundedBox(Color::Fill(), Qt::transparent, 10);
            tile->setFixedSize(32, 32);
            auto* tile_layout = new QHBoxLayout(tile);
            tile_layout->setContentsMargins(0, 0, 0, 0);
            auto* glyph = new QLabel;
            glyph->setPixmap(Spotlight::IconPixmap(QStringLiteral("puzzle-piece"), 16,
                                                   Color::Text(), tile->devicePixelRatioF()));
            tile_layout->addWidget(glyph, 0, Qt::AlignCenter);
            leading_layout->addWidget(tile);
        } else if (version.contains(QStringLiteral("Cheats"), Qt::CaseInsensitive)) {
            auto* glyph = new QLabel;
            glyph->setPixmap(Spotlight::IconPixmap(QStringLiteral("key"), 16,
                                                   Color::TextSecondary(),
                                                   leading->devicePixelRatioF()));
            leading_layout->addWidget(glyph);
        }
        if (!location.isEmpty()) {
            auto* more = new Spotlight::CircleButton(QStringLiteral("dots-three"), 32);
            more->setAccessibleName(tr("More for %1").arg(item->text()));
            more->setFocusPolicy(Qt::StrongFocus);
            auto* menu = new Spotlight::Menu(more);
            menu->addAction(tr("Local mod actions"))->setEnabled(false);
            menu->addAction(Spotlight::Icon(u"folder-open", Color::MenuInk(), 16), tr("Open folder"),
                            this, [location] {
                                QDesktopServices::openUrl(QUrl::fromLocalFile(location));
                            });
            auto* remove = menu->addAction(Spotlight::Icon(u"trash", Color::AccentLight(), 16),
                                           tr("Remove"), this, [this, item] {
                                               addons_tab->AddonDeleteRequested({item->index()});
                                           });
            remove->setProperty("spotlightDestructive", true);
            connect(more, &QAbstractButton::clicked, menu,
                    [menu, more] {
                        menu->popup(more->mapToGlobal(
                            QPoint(more->width() - menu->sizeHint().width(), more->height() + 6)));
                    });
            trailing_layout->addWidget(more);
        }

        if (from_store) {
            ++store_count;
            QStringList facts{tr("Mod Store")};
            if (!found->version.isEmpty()) {
                facts << found->version;
            }
            if (!found->author.isEmpty()) {
                facts << tr("by %1").arg(found->author);
            }
            add_row(store_rows, leading, found->name, facts.join(QStringLiteral(" · ")), trailing);
            continue;
        }
        ++own_count;
        const QString path =
            location.isEmpty() ? QString{} : QDir(load_dir).relativeFilePath(location);
        add_row(own_rows, leading, item->text(),
                version.isEmpty() || path.isEmpty() ? version + path
                                                    : tr("%1 · %2").arg(version, path),
                trailing);
    }

    if (store_count == 0) {
        auto* browse = SettingsPage::Manage(tr("Browse"));
        connect(browse, &QAbstractButton::clicked, this, &ConfigurePerGame::BrowseModsRequested);
        SettingsPage::AddRow(store_rows, tr("No Mod Store mods yet"),
                             tr("Mods you install from the Mod Store show here."),
                             QStringLiteral("storefront"), Tints::Blue(), browse);
    }
    if (own_count == 0) {
        add_empty(own_rows, tr("No mods yet"), tr("Add a folder or ZIP, or browse the Mod Store."));
    }
    if (content_rows->isEmpty()) {
        add_empty(content_rows, tr("No updates or DLC"),
                  tr("Use Install update or DLC… in the game's menu."));
    }
}

void ConfigurePerGame::UpdateSpotlightIdentity() {
    if (settings_page == nullptr) {
        return;
    }
    const QString name = ui->display_name->text().simplified();
    const auto fallback = QString::fromStdString(Common::FS::PathToUTF8String(file_path.stem()));
    const QString title = name.isEmpty() ? ui->display_name->placeholderText().isEmpty()
                                               ? fallback
                                               : ui->display_name->placeholderText()
                                         : name;
    game_title = title;
    settings_page->SetGame(title, shown_icon);
    const QString version = ui->display_version->text();
    if (update_summary != nullptr) {
        update_summary->setText(version.isEmpty() ? tr("Unknown") : version);
    }
}

ConfigurePerGame::~ConfigurePerGame() {
    if (detect_cancel) {
        detect_cancel->store(true);
    }
}

void ConfigurePerGame::done(int result) {
    if (result == QDialog::Accepted && (detect_watcher.isRunning() || !SaveCustomMetadata(true))) {
        return;
    }
    if (detect_cancel) {
        detect_cancel->store(true);
    }
    QDialog::done(result);
}

void ConfigurePerGame::reject() {
    accept();
}

void ConfigurePerGame::ApplyConfiguration() {
    for (const auto tab : *tab_group) {
        tab->ApplyConfiguration();
    }
    addons_tab->ApplyConfiguration();
    input_tab->ApplyConfiguration();
    applets_tab->ApplyConfiguration();
    for (const auto& apply : apply_funcs) {
        apply(system.IsPoweredOn());
    }

    if (Settings::IsDockedMode() && Settings::values.players.GetValue()[0].controller_type ==
                                        Settings::ControllerType::Handheld) {
        Settings::values.use_docked_mode.SetValue(Settings::ConsoleMode::Handheld);
        Settings::values.use_docked_mode.SetGlobal(true);
    }

    system.ApplySettings();
    Settings::LogSettings();

    game_config->SetAutoGraphicsPreset(auto_preset);
    game_config->SaveAllValues();
}
void ConfigurePerGame::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QDialog::changeEvent(event);
}

#ifdef Q_OS_WIN
bool ConfigurePerGame::event(QEvent* event) {
    Spotlight::WindowsWindowFrame::HandleEvent(*this, event);
    return QDialog::event(event);
}

bool ConfigurePerGame::nativeEvent(const QByteArray& event_type, void* message, qintptr* result) {
    if (event_type == QByteArrayLiteral("windows_generic_MSG") && Spotlight::ClientFrame() &&
        window_frame.HandleMessage(*this, message, result)) {
        return true;
    }
    return QDialog::nativeEvent(event_type, message, result);
}
#endif

void ConfigurePerGame::RetranslateUI() {
    ui->retranslateUi(this);
    setWindowTitle(tr("Game Settings"));
    if (save_icon_locally != nullptr) {
        save_icon_locally->setText(
            tr("Save icon for this PC only (do not modify the game file)"));
        save_icon_locally->setToolTip(
            tr("Stores the custom icon in Lichii's artwork folder instead of rewriting the "
               "archive. Uses no extra disk space for the game file."));
    }
    UpdateIconDestinationText();
}

void ConfigurePerGame::LoadFromFile(FileSys::VirtualFile file_) {
    file = std::move(file_);
    loader = file != nullptr ? Loader::GetLoader(system, file, title_id) : nullptr;
    if (settings_page == nullptr) {
        BuildSettings();
        if (file == nullptr) {
            UpdateIconPreview({});
        }
    }
    LoadConfiguration();
}

void ConfigurePerGame::ReloadAddonsAfterModStore(const QSet<QString>& store_toggled) {
    addons_tab->ReloadAfterModStore(store_toggled);
}

void ConfigurePerGame::LoadConfiguration() {
    if (file == nullptr) {
        return;
    }

    addons_tab->LoadFromFile(file);

    ui->display_title_id->setText(
        QStringLiteral("%1").arg(title_id, 16, 16, QLatin1Char{'0'}).toUpper());

    const FileSys::PatchManager pm{title_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto control = pm.GetControlMetadata();

    is_nup_file = loader != nullptr && loader->GetFileType() == Loader::FileType::NUP;
#ifdef LICHII_NX_TOOLS
    is_nx_file = loader != nullptr && loader->GetFileType() == Loader::FileType::NX;
#else
    is_nx_file = false;
#endif
    file_type_label =
        loader != nullptr
            ? QString::fromStdString(Loader::GetFileTypeString(loader->GetFileType()))
            : QString{};
    icon_in_file =
        PerGameArtworkPolicy::IsArchiveIconFormat(is_nup_file, is_nx_file, kNxToolsEnabled);
    if (save_icon_locally != nullptr) {
        save_icon_locally->setVisible(icon_in_file && title_id != 0);
    }
    if (auto* edit_in_file = findChild<QWidget*>(QStringLiteral("editInFile"))) {
        edit_in_file->setVisible(icon_in_file && title_id != 0);
    }
    // Custom artwork is stored per program ID, outside the game file, so it works for every
    // format and while a game runs.
    ui->nup_icon_widget->setVisible(title_id != 0);
    ui->nup_icon_widget->setEnabled(true);
    // The name is stored per program ID too: a rename never touches the game file.
    ui->display_name->setReadOnly(title_id == 0);
    ui->display_name->setToolTip(
        title_id != 0 ? tr("Name shown in the library. Clear it to use the game's own name.")
                      : QString{});

    ui->display_version->setText(loader ? QString::fromStdString(loader->ReadBootVersion(system))
                                        : QString{});
    if (!is_nup_file && control.first != nullptr) {
        ui->display_name->setText(QString::fromStdString(control.first->GetApplicationName()));
        ui->display_developer->setText(QString::fromStdString(control.first->GetDeveloperName()));
    } else if (loader != nullptr) {
        std::string title;
        if (loader->ReadTitle(title) == Loader::ResultStatus::Success) {
            ui->display_name->setText(QString::fromStdString(title));
        } else if (is_nup_file) {
            ui->display_name->setText(
                QFileInfo(QString::fromStdString(file->GetName())).completeBaseName());
        }

        std::string developer;
        if (loader->ReadDeveloper(developer) == Loader::ResultStatus::Success) {
            ui->display_developer->setText(QString::fromStdString(developer));
        }
    }
    original_title = ui->display_name->text().simplified().toStdString();
    ui->display_name->setPlaceholderText(QString::fromStdString(original_title));
    if (const auto custom = QtCommon::Game::ReadCustomTitle(title_id); !custom.empty()) {
        ui->display_name->setText(QString::fromStdString(custom));
    }
    initial_title = ui->display_name->text().simplified().toStdString();
    pending_custom_icon = {};
    archive_icon.reset();
    remove_custom_icon = false;

    file_icon = QPixmap{};
    const auto file_type = loader != nullptr ? loader->GetFileType() : Loader::FileType::Unknown;
    if (PerGameArtworkPolicy::ShouldUseControlMetadataFallbackIcon(file_type) &&
        control.second != nullptr) {
        // A package's icon entry can claim far more than its NCA holds.
        const auto bytes = FileSys::ReadDeliveredBytes(*control.second, control.second->GetSize());
        file_icon.loadFromData(bytes.data(), static_cast<u32>(bytes.size()));
    } else if (loader != nullptr) {
        std::vector<u8> bytes;
        if (loader->ReadIcon(bytes) == Loader::ResultStatus::Success) {
            file_icon.loadFromData(bytes.data(), static_cast<u32>(bytes.size()));
        }
    }
    QPixmap custom_icon;
    if (const auto custom = QtCommon::Game::ReadCustomArtwork(title_id); !custom.empty()) {
        custom_icon.loadFromData(custom.data(), static_cast<u32>(custom.size()));
    }
    has_custom_icon = !custom_icon.isNull();
    if (save_icon_locally != nullptr) {
        const QSignalBlocker blocker(save_icon_locally);
        save_icon_locally->setChecked(
            PerGameArtworkPolicy::DefaultSaveIconLocally(icon_in_file, has_custom_icon));
    }
    UpdateIconDestinationText();
    UpdateIconPreview(has_custom_icon ? custom_icon : file_icon);
    UpdateRemoveIconButton();

    ui->display_filename->setText(QString::fromStdString(file->GetName()));

    if (loader != nullptr) {
        ui->display_format->setText(
            QString::fromStdString(Loader::GetFileTypeString(loader->GetFileType())));
    }

    const auto valueText = QtCommon::ReadableByteSize(file->GetSize());
    ui->display_size->setText(valueText);
}

void ConfigurePerGame::UpdateIconPreview(const QPixmap& map) {
    shown_icon = map;
    const qreal dpr = devicePixelRatioF();
    if (artwork_image != nullptr) {
        artwork_image->setPixmap(Spotlight::SettingsPage::WholeIcon(map, artwork_image->width(), dpr));
    }
    if (info_image != nullptr) {
        info_image->setPixmap(Spotlight::SettingsPage::WholeIcon(map, info_image->width(), dpr));
    }
    UpdateSpotlightIdentity();
}

void ConfigurePerGame::StageCustomIcon(QImage icon) {
    if (icon.isNull()) {
        return;
    }
    pending_custom_icon = std::move(icon);
    archive_icon.reset();
    remove_custom_icon = false;
    UpdateIconPreview(QPixmap::fromImage(pending_custom_icon));
    UpdateRemoveIconButton();
}

void ConfigurePerGame::OnBrowseIiDB() {
    if (!file || title_id == 0 || detect_watcher.isRunning()) {
        return;
    }
    auto title = ui->display_name->text().simplified();
    if (title.isEmpty()) {
        title = QString::fromStdString(original_title);
    }
    IiDB::Client client{IiDB::SessionRateLimits()};
    IiDB::ArtworkDialog dialog(this, title, IiDB::SessionKey(), client);
    if (dialog.exec() == QDialog::Accepted) {
        StageCustomIcon(dialog.TakeIcon());
    }
}

void ConfigurePerGame::OnUploadNupIcon() {
    if (title_id == 0 || detect_watcher.isRunning()) {
        return;
    }
    const QString default_dir =
        file_path.has_parent_path()
            ? QString::fromStdString(Common::FS::PathToUTF8String(file_path.parent_path()))
            : QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    const QString selected = QtCommon::Frontend::GetOpenFileName(
        tr("Select Game Icon"), default_dir,
        tr("Images (*.png *.jpg *.jpeg *.bmp *.webp);;All Files (*)"));
    if (selected.isEmpty()) {
        return;
    }
    QImage img = ReadIconFile(selected);
    if (img.isNull()) {
        QMessageBox::warning(this, tr("Invalid Image"),
                             tr("Select a PNG, JPEG, BMP or WebP image up to 8 MiB, "
                                "8192 pixels per side and 16 megapixels."));
        return;
    }
    StageCustomIcon(ArtworkImage::SquareIcon(img));
}

void ConfigurePerGame::OnRemoveCustomIcon() {
    if (title_id == 0 || detect_watcher.isRunning()) {
        return;
    }
    // Drops a picked image that is not saved yet, and the saved artwork when Game Settings closes.
    pending_custom_icon = {};
    archive_icon.reset();
    remove_custom_icon = has_custom_icon;
    UpdateIconPreview(file_icon);
    UpdateRemoveIconButton();
}

void ConfigurePerGame::UpdateRemoveIconButton() {
    ui->button_remove_icon->setEnabled(!pending_custom_icon.isNull() ||
                                       (has_custom_icon && !remove_custom_icon));
}

bool ConfigurePerGame::ShouldWriteIconToArchive() const {
    return PerGameArtworkPolicy::ShouldWriteIconToArchive(
        icon_in_file, save_icon_locally != nullptr && save_icon_locally->isChecked());
}

void ConfigurePerGame::UpdateIconDestinationText() {
    if (icon_destination == nullptr) {
        return;
    }
    if (is_nup_file) {
        icon_destination->setText(
            ShouldWriteIconToArchive()
                ? tr("Icons you pick are written into the NUP file when you close Game "
                     "Settings, so they show on every PC.")
                : tr("Icons you pick are saved for this PC only: the NUP file is not changed."));
    } else if (is_nx_file) {
        icon_destination->setText(
            ShouldWriteIconToArchive()
                ? tr("Icons you pick are written into the NX archive when you close Game "
                     "Settings, so they show on every PC.")
                : tr("Icons you pick are saved for this PC only: the NX archive is not changed."));
    } else {
        icon_destination->setText(
            tr("Icons you pick are saved for this PC only: %1 files are never changed.")
                .arg(file_type_label.isEmpty() ? tr("game") : file_type_label));
    }
}

void ConfigurePerGame::OnDetectNupIcon() {
    if (title_id == 0 || detect_watcher.isRunning()) {
        return;
    }
    QString query_qstr = ui->display_name->text().trimmed();
    if (query_qstr.isEmpty()) {
        query_qstr = QFileInfo(QString::fromStdString(
            Common::FS::PathToUTF8String(file_path))).completeBaseName();
    }
    const std::string raw_query = query_qstr.toStdString();
    if (raw_query.empty() && title_id == 0) {
        QMessageBox::information(this, tr("Detect Icon"),
                                 tr("Please enter a game name first so the icon can be detected."));
        return;
    }
    if (raw_query.size() > 1024) {
        QMessageBox::information(this, tr("Detect Icon"),
                                 tr("The game name is too long to search."));
        return;
    }

    ui->button_detect_icon->setText(tr("Detecting icon…"));
    ui->button_detect_icon->setEnabled(false);
    ui->button_upload_icon->setEnabled(false);
    ui->button_browse_iidb->setEnabled(false);
    ui->button_remove_icon->setEnabled(false);
    ui->display_name->setEnabled(false);
    ui->allow_online_detection->setEnabled(false);
    if (save_icon_locally != nullptr) {
        save_icon_locally->setEnabled(false);
    }

    if (artwork_detecting != nullptr) {
        artwork_detecting->show();
    }
    if (artwork_problem != nullptr) {
        artwork_problem->hide();
    }
    detect_cancel = std::make_shared<std::atomic_bool>(false);
    const bool allow_online = ui->allow_online_detection->isChecked();
    detect_watcher.setFuture(QtConcurrent::run(
        [raw_query, tid = title_id, nup_path = file_path, allow_online, cancel = detect_cancel] {
            DetectIconResult out;
            out.error = "Icon detection timed out.";
            DetectionBudget budget{cancel};
            try {
                const std::string search_name = ResolveGameNameAlias(raw_query, tid);
                if (search_name != raw_query) {
                    out.resolved_title = search_name;
                }
                const std::string slug = NormalizeGameSlug(search_name);
                const auto try_decode_bytes = [&](const std::string& bytes) {
                    if (budget.Stopped() || bytes.size() > MaxIconBytes) {
                        return false;
                    }
                    out.icon = ArtworkImage::SquareIcon(
                        ArtworkImage::Decode(QByteArray(bytes.data(), static_cast<int>(bytes.size()))));
                    return !out.icon.isNull();
                };

                // 1. Check local image files next to the NUP archive
                if (!nup_path.empty()) {
                    const auto dir = nup_path.parent_path();
                    const auto stem = Common::FS::PathToUTF8String(nup_path.stem());
                    for (const auto& base : {slug, stem, std::string{"icon"}}) {
                        if (base.empty()) {
                            continue;
                        }
                        for (const char* ext : {".png", ".jpg", ".jpeg", ".webp"}) {
                            if (budget.Stopped()) {
                                return out;
                            }
                            const auto candidate = dir / Common::FS::ToU8String(base + ext);
                            out.icon = ArtworkImage::SquareIcon(ReadIconFile(
                                QString::fromStdString(Common::FS::PathToUTF8String(candidate))));
                            if (!out.icon.isNull()) {
                                return out;
                            }
                        }
                    }
                }
                if (!allow_online) {
                    out.error = "No matching local icon was found. Select Allow online lookup to "
                                "search online, or upload an image.";
                    return out;
                }

                // 2. Check Eden official boxart repository
                if (!slug.empty()) {
                    std::vector<std::string> candidate_slugs{slug};
                    if (!slug.starts_with("the-legend-of-")) {
                        candidate_slugs.push_back("the-legend-of-" + slug);
                    }
                    if (!slug.starts_with("super-")) {
                        candidate_slugs.push_back("super-" + slug);
                    }
                    for (const auto& s : candidate_slugs) {
                        if (budget.Stopped()) {
                            break;
                        }
                        const auto url = fmt::format(
                            "https://raw.githubusercontent.com/eden-emulator/boxart/"
                            "refs/heads/master/img/{}.png",
                            s);
                        if (const auto body = HttpGetUrl(url, budget);
                            body && try_decode_bytes(*body)) {
                            return out;
                        }
                    }
                }

                // 3. Query Wikipedia pageimages API (handles Switch & Switch 2 games)
                if (!search_name.empty()) {
                    for (const auto& suffix : {" video game", " Nintendo", ""}) {
                        if (budget.Stopped()) {
                            break;
                        }
                        const std::string api_url = fmt::format(
                            "https://en.wikipedia.org/w/api.php?action=query&format=json"
                            "&generator=search"
                            "&gsrsearch={}&gsrlimit=8&prop=pageimages&piprop=thumbnail|original"
                            "&pithumbsize=512&pilicense=any",
                            UrlEncode(search_name + suffix));
                        const auto json_body = HttpGetUrl(api_url, budget, 256 * 1024);
                        if (!json_body) {
                            continue;
                        }
                        const auto parsed = nlohmann::json::parse(
                            *json_body,
                            [](int depth, nlohmann::json::parse_event_t, nlohmann::json&) {
                                return depth < 32;
                            },
                            false);
                        if (parsed.is_discarded() || !parsed.is_object() ||
                            !parsed.contains("query") || !parsed["query"].is_object() ||
                            !parsed["query"].contains("pages") ||
                            !parsed["query"]["pages"].is_object()) {
                            continue;
                        }
                        struct WikiCandidate {
                            int score{};
                            int index{};
                            std::string img_url;
                        };
                        std::vector<WikiCandidate> candidates;
                        int pages_left = 8;
                        for (const auto& [_, page] : parsed["query"]["pages"].items()) {
                            if (budget.Stopped() || pages_left-- <= 0) {
                                break;
                            }
                            if (!page.is_object() || !page.contains("title") ||
                                !page["title"].is_string()) {
                                continue;
                            }
                            std::string img_url;
                            for (const auto* image : {"thumbnail", "original"}) {
                                if (page.contains(image) && page[image].is_object() &&
                                    page[image].contains("source") &&
                                    page[image]["source"].is_string()) {
                                    img_url = page[image]["source"].get<std::string>();
                                    break;
                                }
                            }
                            const auto page_title = page["title"].get<std::string>();
                            if (img_url.empty() || img_url.size() > 4096 ||
                                page_title.size() > 1024) {
                                continue;
                            }
                            const int page_index =
                                page.contains("index") && page["index"].is_number_integer()
                                    ? page["index"].get<int>()
                                    : 99;
                            candidates.push_back({ScoreCandidateTitle(page_title, search_name),
                                                  page_index, std::move(img_url)});
                        }
                        std::ranges::sort(candidates, [](const auto& a, const auto& b) {
                            if (a.score != b.score) {
                                return a.score > b.score;
                            }
                            return a.index < b.index;
                        });
                        int images_left = 3;
                        for (const auto& cand : candidates) {
                            if (budget.Stopped() || images_left-- <= 0) {
                                break;
                            }
                            if (const auto body = HttpGetUrl(cand.img_url, budget);
                                body && try_decode_bytes(*body)) {
                                return out;
                            }
                        }
                    }
                }

                // 4. Fallback to Bing square game icon thumbnail search
                if (!budget.Stopped() && !search_name.empty()) {
                    const std::string bing_url = fmt::format(
                        "https://www.bing.com/images/search?q={}&qft=+filterui:aspect-square",
                        UrlEncode(search_name + " nintendo switch game icon cover"));
                    if (const auto html = HttpGetUrl(bing_url, budget, 256 * 1024)) {
                        const QRegularExpression thumb_re(QStringLiteral(
                            R"(https://(?:tse[1-4]\.mm|th)\.bing\.com/th/id/OIP\.[A-Za-z0-9_\-]+)"));
                        auto matches = thumb_re.globalMatch(QString::fromStdString(*html));
                        int images_left = 4;
                        while (!budget.Stopped() && images_left-- > 0 && matches.hasNext()) {
                            const auto thumb_url =
                                matches.next().captured().toStdString() + "?w=256&h=256&c=7";
                            if (const auto body = HttpGetUrl(thumb_url, budget);
                                body && try_decode_bytes(*body)) {
                                return out;
                            }
                        }
                    }
                }

                out.error = budget.Stopped()
                                ? "Icon detection timed out."
                                : fmt::format("Could not find a matching icon for \"{}\".",
                                              search_name);
            } catch (const std::exception&) {
                out.error = "Icon detection failed. Try uploading an image instead.";
            }
            return out;
        }));
}

bool ConfigurePerGame::SaveCustomMetadata(bool show_error) {
    const PerGameArtworkPolicy::MetadataSaveState state{
        .title_id = title_id,
        .icon_in_file = icon_in_file,
        .save_icon_locally_checked = save_icon_locally != nullptr && save_icon_locally->isChecked(),
        .original_title = original_title,
        .initial_title = initial_title,
        .new_title = ui->display_name->text().simplified().toStdString(),
        .remove_custom_icon = remove_custom_icon,
        .has_custom_icon = has_custom_icon,
        .pending_custom_icon = pending_custom_icon,
        .archive_icon = archive_icon,
        .title_changed = title_changed,
        .renamed_title = renamed_title,
    };
    const PerGameArtworkPolicy::MetadataSaveCallbacks callbacks{
        .remove_artwork = [](u64 id) { return QtCommon::Game::RemoveCustomArtwork(id); },
        .save_title = [](u64 id, const std::string& custom_title) {
            return QtCommon::Game::SaveCustomTitle(id, custom_title);
        },
        .save_artwork = [](u64 id, const QImage& image) {
            return QtCommon::Game::SaveCustomArtwork(id, image);
        },
        .encode_archive_icon = [](const QImage& image) -> std::optional<QByteArray> {
            return EncodeArchiveIcon(image, image.rect());
        },
        .on_artwork_changed =
            [this] {
                UpdateRemoveIconButton();
                UISettings::values.is_game_list_reload_pending.exchange(true);
                emit CustomArtworkChanged(title_id);
            },
        .on_reload_needed =
            [] { UISettings::values.is_game_list_reload_pending.exchange(true); },
    };
    switch (PerGameArtworkPolicy::CommitCustomMetadata(state, callbacks)) {
    case PerGameArtworkPolicy::SaveFailure::None:
        return true;
    case PerGameArtworkPolicy::SaveFailure::RemoveArtwork:
        if (show_error) {
            ShowArtworkProblem(tr("The artwork could not be removed. Game Settings remains open "
                                  "so you can try again."),
                               true);
        }
        return false;
    case PerGameArtworkPolicy::SaveFailure::SaveTitle:
        if (show_error) {
            ShowArtworkProblem(tr("The game name could not be saved. Game Settings remains open "
                                  "so you can try again."),
                               true);
        }
        return false;
    case PerGameArtworkPolicy::SaveFailure::SaveArtwork:
        if (show_error) {
            ShowArtworkProblem(tr("The artwork could not be saved. Game Settings remains open so "
                                  "you can try again."),
                               true);
        }
        return false;
    }
    return false;
}
