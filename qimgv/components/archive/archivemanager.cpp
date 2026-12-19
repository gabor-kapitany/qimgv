#include "archivemanager.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QCoreApplication>

#include "settings.h"

#ifdef USE_ARCHIVE
#include <archive.h>
#include <archive_entry.h>
#endif

#ifdef Q_OS_WIN32
static const Qt::CaseSensitivity pathCase = Qt::CaseInsensitive;
#else
static const Qt::CaseSensitivity pathCase = Qt::CaseSensitive;
#endif

// The lock sits next to the folder (<hash>.lock), so it is never shown
// and can be checked before touching the folder.
static QString lockPathFor(const QString &root) {
    return root + ".lock";
}

ArchiveManager::ArchiveManager() {
    if(isEnabled())
        removeStaleDirs();
}

ArchiveManager::~ArchiveManager() {
    releaseUnused("");
}

bool ArchiveManager::isEnabled() {
#ifdef USE_ARCHIVE
    return true;
#else
    return false;
#endif
}

QStringList ArchiveManager::archiveExtensions() {
    if(!isEnabled())
        return {};
    return { "zip", "cbz", "rar", "cbr", "7z", "cb7", "tar", "cbt" };
}

bool ArchiveManager::isArchive(const QString &path) {
    if(!isEnabled())
        return false;
    int dot = path.lastIndexOf('.');
    if(dot < 0)
        return false;
    QString ext = path.mid(dot + 1).toLower();
    return archiveExtensions().contains(ext);
}

QString ArchiveManager::baseDir() const {
    return QDir::cleanPath(settings->tmpDir() + "archives");
}

// Folders left behind by a crash, or by files that were still in use
// (Windows won't delete open files). A folder whose lock can be taken
// belongs to no running qimgv instance, so it is safe to delete.
void ArchiveManager::removeStaleDirs() {
    QDir base(baseDir());
    if(!base.exists())
        return;
    const auto dirs = base.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    for(const auto &name : dirs) {
        QString path = base.absoluteFilePath(name);
        QLockFile lock(lockPathFor(path));
        lock.setStaleLockTime(0);
        if(lock.tryLock(0)) {
            QDir(path).removeRecursively();
            lock.unlock();
        }
    }
}

bool ArchiveManager::isSameOrInside(const QString &path, const QString &dir) {
    if(dir.isEmpty())
        return false;
    if(path.compare(dir, pathCase) == 0)
        return true;
    return path.startsWith(dir + "/", pathCase);
}

const ArchiveManager::OpenArchive *ArchiveManager::findByContainedPath(const QString &path) const {
    for(const auto &a : mOpen)
        if(isSameOrInside(path, a.root))
            return &a;
    return nullptr;
}

bool ArchiveManager::isInsideArchive(const QString &path) const {
    return findByContainedPath(path) != nullptr;
}

QString ArchiveManager::archivePathFor(const QString &path) const {
    auto a = findByContainedPath(path);
    return a ? a->archivePath : QString();
}

QString ArchiveManager::extractRootFor(const QString &path) const {
    auto a = findByContainedPath(path);
    return a ? a->root : QString();
}

QString ArchiveManager::toDisplayPath(const QString &path) const {
    auto a = findByContainedPath(path);
    if(!a)
        return path;
    return a->archivePath + path.mid(a->root.length());
}

QString ArchiveManager::fromDisplayPath(const QString &path) const {
    QString clean = QDir::cleanPath(path);
    for(const auto &a : mOpen) {
        if(clean.startsWith(a.archivePath + "/", pathCase))
            return a.root + clean.mid(a.archivePath.length());
    }
    return path;
}

QString ArchiveManager::open(const QString &_archivePath, QString &errorString) {
    if(!isEnabled()) {
        errorString = QCoreApplication::translate("ArchiveManager", "Archive support is not available in this build.");
        return "";
    }
    QFileInfo fi(_archivePath);
    if(!fi.isFile() || !fi.isReadable()) {
        errorString = QCoreApplication::translate("ArchiveManager", "Cannot read archive: ") + _archivePath;
        return "";
    }
    QString archivePath = QDir::cleanPath(fi.absoluteFilePath());

    // already open?
    for(const auto &a : mOpen) {
        if(a.archivePath.compare(archivePath, pathCase) == 0)
            return a.root;
    }

    // The folder name depends on the archive's path, size and date. This way
    // the thumbnail cache (keyed by file path) keeps working between sessions.
    QByteArray key = archivePath.toUtf8()
                   + QByteArray::number(fi.size())
                   + QByteArray::number(fi.lastModified().toMSecsSinceEpoch());
    QString hash = QString(QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex());

    QDir().mkpath(baseDir());
    QString root = baseDir() + "/" + hash;
    auto lock = std::make_unique<QLockFile>(lockPathFor(root));
    lock->setStaleLockTime(0);
    if(!lock->tryLock(0)) {
        // another qimgv instance has this archive open; use our own copy
        root += "-" + QString::number(QCoreApplication::applicationPid());
        lock = std::make_unique<QLockFile>(lockPathFor(root));
        lock->setStaleLockTime(0);
        if(!lock->tryLock(0)) {
            errorString = QCoreApplication::translate("ArchiveManager", "Cannot create temporary folder for archive.");
            return "";
        }
    }
    // leftovers from an earlier run
    QDir(root).removeRecursively();
    if(!QDir().mkpath(root)) {
        errorString = QCoreApplication::translate("ArchiveManager", "Cannot create temporary folder for archive.");
        return "";
    }

    if(!extract(archivePath, root, errorString)) {
        QDir(root).removeRecursively();
        lock->unlock();
        return "";
    }
    OpenArchive a;
    a.archivePath = archivePath;
    a.root = root;
    a.lock = std::move(lock);
    mOpen.push_back(std::move(a));
    return root;
}

void ArchiveManager::removeDir(OpenArchive &a) {
    if(!QDir(a.root).removeRecursively())
        qDebug() << "[ArchiveManager] could not fully remove" << a.root << "(will retry on next start)";
    if(a.lock)
        a.lock->unlock();
}

void ArchiveManager::releaseUnused(const QString &currentDir) {
    for(auto it = mOpen.begin(); it != mOpen.end();) {
        if(!isSameOrInside(currentDir, it->root)) {
            removeDir(*it);
            it = mOpen.erase(it);
        } else {
            ++it;
        }
    }
}

// Turns an archive entry name into a safe relative path:
// no absolute paths, no "..", no characters Windows can't store.
QString ArchiveManager::sanitizeEntryPath(const QString &entryPath) {
    QString p = entryPath;
    p.replace('\\', '/');
    const QStringList parts = p.split('/');
    QStringList clean;
    for(QString part : parts) {
        if(part.isEmpty() || part == ".")
            continue;
        if(part == "..")
            return ""; // refuse path traversal entirely
        for(QChar &c : part) {
            if(c < QChar(32) || QString("<>:\"|?*").contains(c))
                c = '_';
        }
        // windows silently drops trailing dots and spaces
        while(part.endsWith('.') || part.endsWith(' '))
            part.chop(1);
        if(part.isEmpty())
            part = "_";
        clean << part;
    }
    return clean.join('/');
}

#ifdef USE_ARCHIVE
// entry name as unicode; how well this works depends on how the archive
// was made (zip files from old Windows tools often use local code pages)
static QString entryName(struct archive_entry *entry) {
#ifdef Q_OS_WIN32
    if(const wchar_t *w = archive_entry_pathname_w(entry))
        return QString::fromWCharArray(w);
#endif
    if(const char *utf8 = archive_entry_pathname_utf8(entry))
        return QString::fromUtf8(utf8);
    if(const char *raw = archive_entry_pathname(entry))
        return QString::fromLocal8Bit(raw);
    return QString();
}
#endif

bool ArchiveManager::extract(const QString &archivePath, const QString &destDir, QString &errorString) const {
#ifndef USE_ARCHIVE
    Q_UNUSED(archivePath) Q_UNUSED(destDir)
    errorString = "Archive support is not available in this build.";
    return false;
#else
    // only unpack what qimgv can actually show
    QRegularExpression supported(settings->supportedFormatsRegex(), QRegularExpression::CaseInsensitiveOption);

    struct archive *a = archive_read_new();
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
#ifdef Q_OS_WIN32
    int r = archive_read_open_filename_w(a, reinterpret_cast<const wchar_t*>(archivePath.utf16()), 1 << 16);
#else
    int r = archive_read_open_filename(a, QFile::encodeName(archivePath).constData(), 1 << 16);
#endif
    if(r != ARCHIVE_OK) {
        errorString = QCoreApplication::translate("ArchiveManager", "Cannot open archive: ") + QString::fromUtf8(archive_error_string(a));
        archive_read_free(a);
        return false;
    }

    QByteArray buffer(1 << 16, Qt::Uninitialized);
    struct archive_entry *entry;
    int extracted = 0;
    QString lastError;
    while(true) {
        r = archive_read_next_header(a, &entry);
        if(r == ARCHIVE_EOF)
            break;
        if(r == ARCHIVE_WARN) {
            qDebug() << "[ArchiveManager]" << archive_error_string(a);
        } else if(r != ARCHIVE_OK) {
            lastError = QString::fromUtf8(archive_error_string(a));
            break; // ARCHIVE_RETRY / FAILED / FATAL: the rest is unreadable
        }
        if(archive_entry_filetype(entry) != AE_IFREG)
            continue;

        QString relPath = sanitizeEntryPath(entryName(entry));
        if(relPath.isEmpty() || !supported.match(relPath.section('/', -1)).hasMatch())
            continue;

        QString outPath = destDir + "/" + relPath;
        QDir().mkpath(QFileInfo(outPath).absolutePath());
        QFile out(outPath);
        if(!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            lastError = out.errorString();
            continue;
        }
        bool ok = true;
        la_ssize_t n;
        while((n = archive_read_data(a, buffer.data(), buffer.size())) > 0) {
            if(out.write(buffer.constData(), n) != n) {
                ok = false;
                lastError = out.errorString();
                break;
            }
        }
        if(n < 0) {
            ok = false;
            lastError = QString::fromUtf8(archive_error_string(a)); // e.g. encrypted entry
        }
        if(ok && archive_entry_mtime_is_set(entry))
            out.setFileTime(QDateTime::fromSecsSinceEpoch(archive_entry_mtime(entry)), QFileDevice::FileModificationTime);
        out.close();
        if(ok)
            extracted++;
        else
            out.remove();
    }
    archive_read_free(a);

    if(!lastError.isEmpty())
        qDebug() << "[ArchiveManager]" << archivePath << lastError;
    if(extracted == 0 && !lastError.isEmpty()) {
        errorString = QCoreApplication::translate("ArchiveManager", "Cannot read archive: ") + lastError;
        return false;
    }
    return true;
#endif
}
