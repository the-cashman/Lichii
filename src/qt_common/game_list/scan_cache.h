// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QMap>
#include <QSaveFile>
#include <QStringList>

#include "core/loader/loose_metadata.h"

namespace GameListScanCache {

struct Stamp {
    qint64 size{};
    qint64 mtime{};

    bool operator==(const Stamp&) const = default;
};

inline QString ToString(const std::filesystem::path& path) {
    const auto utf8 = path.generic_u8string();
    return QString::fromUtf8(reinterpret_cast<const char*>(utf8.data()), qsizetype(utf8.size()));
}

inline std::optional<Stamp> ReadStamp(const QString& path) {
    namespace fs = std::filesystem;
    const fs::path native{path.toStdU16String()};
    std::error_code ec;
    const auto status = fs::status(native, ec);
    if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status))) {
        return std::nullopt;
    }
    const auto modified = fs::last_write_time(native, ec);
    if (ec) {
        return std::nullopt;
    }
    const qint64 size =
        fs::is_directory(status) ? -1 : static_cast<qint64>(fs::file_size(native, ec));
    if (ec) {
        return std::nullopt;
    }
    return Stamp{size, static_cast<qint64>(modified.time_since_epoch().count())};
}

inline bool InDirectory(const QString& path, const QString& directory) {
    if (path == directory) {
        return true;
    }
    return path.startsWith(directory.endsWith(u'/') ? directory : QString(directory + u'/'));
}

inline QStringList LooseMetadataDirectories(const QString& path) {
    namespace fs = std::filesystem;
    auto dir = fs::path{path.toStdU16String()}.parent_path();
    QStringList dirs{ToString(dir)};
    while (dirs.size() < static_cast<qsizetype>(Loader::LooseMetadata::MaxDirectories)) {
        const auto parent = dir.parent_path();
        if (parent == dir || parent.empty() || parent == parent.root_path()) {
            break;
        }
        dirs.append(ToString(parent));
        if (!Loader::LooseMetadata::IsStorageDirectory(ToString(parent.filename()).toStdString())) {
            break;
        }
        dir = parent;
    }
    return dirs;
}

struct Row {
    QString path;
    QString name;
    QString file_type;
    QString patches;
    QString missing_key_reason;
    QByteArray icon;
    QByteArray configuration;
    quint64 program_id{};
    quint64 size{};
    bool switch2{};
    bool loose{};
    bool can_forward{};

    bool operator==(const Row&) const = default;
};

struct Slice {
    quint64 offset{};
    quint64 size{};
    QString name;

    bool operator==(const Slice&) const = default;
};

struct ManualEntry {
    Slice slice;
    quint64 title_id{};
    quint32 version{};
    QString version_string;
    quint8 title_type{};
    quint8 content_type{};

    bool operator==(const ManualEntry&) const = default;
};

struct File {
    Stamp stamp;
    QMap<QString, Stamp> sidecars;
    bool rebuild_manual{};
    QList<Slice> tickets;
    QList<ManualEntry> manual_entries;
    QList<quint64> manual_titles;
    QList<Row> rows;

    bool operator==(const File&) const = default;
};

struct Directory {
    Stamp stamp;
    bool present{};
    QStringList directories;
    QStringList files;

    bool operator==(const Directory&) const = default;
};

struct Source {
    QString path;
    bool deep_scan{};
    QMap<QString, Directory> directories;
    QMap<QString, File> files;
    QList<Row> installed_rows;
    QStringList watch_paths;
    QStringList watch_files;

    bool operator==(const Source&) const = default;
};

inline QDataStream& operator<<(QDataStream& out, const Stamp& stamp) {
    return out << stamp.size << stamp.mtime;
}

inline QDataStream& operator>>(QDataStream& in, Stamp& stamp) {
    return in >> stamp.size >> stamp.mtime;
}

inline QDataStream& operator<<(QDataStream& out, const Row& row) {
    return out << row.path << row.name << row.file_type << row.patches << row.missing_key_reason
               << row.icon << row.configuration << row.program_id << row.size << row.switch2 << row.loose
               << row.can_forward;
}

inline QDataStream& operator>>(QDataStream& in, Row& row) {
    return in >> row.path >> row.name >> row.file_type >> row.patches >> row.missing_key_reason >>
           row.icon >> row.configuration >> row.program_id >> row.size >> row.switch2 >> row.loose >>
           row.can_forward;
}

inline QDataStream& operator<<(QDataStream& out, const Slice& slice) {
    return out << slice.offset << slice.size << slice.name;
}

inline QDataStream& operator>>(QDataStream& in, Slice& slice) {
    return in >> slice.offset >> slice.size >> slice.name;
}

inline QDataStream& operator<<(QDataStream& out, const ManualEntry& entry) {
    return out << entry.slice << entry.title_id << entry.version << entry.version_string
               << entry.title_type << entry.content_type;
}

inline QDataStream& operator>>(QDataStream& in, ManualEntry& entry) {
    return in >> entry.slice >> entry.title_id >> entry.version >> entry.version_string >>
           entry.title_type >> entry.content_type;
}

inline QDataStream& operator<<(QDataStream& out, const File& file) {
    return out << file.stamp << file.sidecars << file.rebuild_manual
               << file.tickets << file.manual_entries << file.manual_titles << file.rows;
}

inline QDataStream& operator>>(QDataStream& in, File& file) {
    return in >> file.stamp >> file.sidecars >> file.rebuild_manual >>
           file.tickets >> file.manual_entries >> file.manual_titles >> file.rows;
}

inline QDataStream& operator<<(QDataStream& out, const Directory& directory) {
    return out << directory.stamp << directory.present << directory.directories << directory.files;
}

inline QDataStream& operator>>(QDataStream& in, Directory& directory) {
    return in >> directory.stamp >> directory.present >> directory.directories >> directory.files;
}

inline QDataStream& operator<<(QDataStream& out, const Source& source) {
    return out << source.path << source.deep_scan << source.directories << source.files
               << source.installed_rows << source.watch_paths << source.watch_files;
}

inline QDataStream& operator>>(QDataStream& in, Source& source) {
    return in >> source.path >> source.deep_scan >> source.directories >> source.files >>
           source.installed_rows >> source.watch_paths >> source.watch_files;
}

struct Cache {
    QByteArray context;
    QByteArray dependencies;
    QByteArray firmware;
    QMap<quint64, QByteArray> storage_titles;
    QList<Source> sources;

    bool operator==(const Cache&) const = default;

    static Cache Load(const QString& path) {
        QFile file{path};
        if (!file.open(QIODevice::ReadOnly) || file.size() > MAX_SIZE) {
            return {};
        }
        QDataStream in{&file};
        in.setVersion(QDataStream::Qt_6_0);
        quint32 magic{}, version{};
        in >> magic >> version;
        if (magic != MAGIC || version != VERSION) {
            return {};
        }
        Cache cache;
        in >> cache.context >> cache.dependencies >> cache.firmware >> cache.storage_titles >>
            cache.sources;
        if (in.status() != QDataStream::Ok || !in.atEnd()) {
            return {};
        }
        return cache;
    }

    bool Save(const QString& path) const {
        QSaveFile file{path};
        if (!QDir{}.mkpath(QFileInfo{path}.absolutePath()) || !file.open(QIODevice::WriteOnly)) {
            return false;
        }
        QDataStream out{&file};
        out.setVersion(QDataStream::Qt_6_0);
        out << MAGIC << VERSION << context << dependencies << firmware << storage_titles << sources;
        if (out.status() != QDataStream::Ok || file.size() > MAX_SIZE) {
            return false;
        }
        return file.commit();
    }

private:
    static constexpr quint32 MAGIC = 0x4c58474c;
    static constexpr quint32 VERSION = 3;
    static constexpr qint64 MAX_SIZE = 128 * 1024 * 1024;
};

} // namespace GameListScanCache
