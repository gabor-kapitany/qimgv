#include "archivemanager.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QCoreApplication>
#include <QRegularExpression>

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

static ArchiveManager *sInstance = nullptr;

// The lock sits next to the folder (<hash>.lock), so it is never shown
// and can be checked before touching the folder.
static QString lockPathFor(const QString &root) {
    return root + ".lock";
}

ArchiveManager::ArchiveManager() {
    sInstance = this;
    if(isEnabled())
        removeStaleDirs();
}

ArchiveManager::~ArchiveManager() {
    releaseUnused("");
    if(sInstance == this)
        sInstance = nullptr;
}

ArchiveManager *ArchiveManager::instance() {
    return sInstance;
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

static QString extensionOf(const QString &path) {
    int dot = path.lastIndexOf('.');
    return dot < 0 ? QString() : path.mid(dot + 1).toLower();
}

bool ArchiveManager::isArchive(const QString &path) {
    if(!isEnabled())
        return false;
    return archiveExtensions().contains(extensionOf(path));
}

bool ArchiveManager::isExtractPath(const QString &path) {
    return isEnabled() && isSameOrInside(path, baseDir());
}

QString ArchiveManager::baseDir() {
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

// ---------------------------------------------------------------- path helpers

bool ArchiveManager::isSameOrInside(const QString &path, const QString &dir) {
    if(dir.isEmpty())
        return false;
    if(path.compare(dir, pathCase) == 0)
        return true;
    return path.startsWith(dir + "/", pathCase);
}

QString ArchiveManager::relativePath(const QString &root, const QString &path) {
    return path.length() <= root.length() ? QString() : path.mid(root.length() + 1);
}

// main thread only (mOpen is only changed from the main thread)
const ArchiveManager::OpenArchive *ArchiveManager::findByContainedPath(const QString &path) const {
    for(const auto &a : mOpen)
        if(isSameOrInside(path, a->root()))
            return a.get();
    return nullptr;
}

// any thread
std::shared_ptr<ArchiveManager::Shared> ArchiveManager::sharedFor(const QString &path, QString &relPath) const {
    if(!isExtractPath(path))
        return nullptr;
    QMutexLocker locker(&mOpenMutex);
    for(const auto &a : mOpen) {
        if(isSameOrInside(path, a->root())) {
            relPath = relativePath(a->root(), path);
            return a->shared;
        }
    }
    return nullptr;
}

bool ArchiveManager::isInsideArchive(const QString &path) const {
    return findByContainedPath(path) != nullptr;
}

QString ArchiveManager::archivePathFor(const QString &path) const {
    auto a = findByContainedPath(path);
    return a ? a->archivePath() : QString();
}

QString ArchiveManager::extractRootFor(const QString &path) const {
    auto a = findByContainedPath(path);
    return a ? a->root() : QString();
}

QString ArchiveManager::toDisplayPath(const QString &path) const {
    auto a = findByContainedPath(path);
    if(!a)
        return path;
    return a->archivePath() + path.mid(a->root().length());
}

QString ArchiveManager::fromDisplayPath(const QString &path) const {
    QString clean = QDir::cleanPath(path);
    for(const auto &a : mOpen) {
        if(clean.startsWith(a->archivePath() + "/", pathCase))
            return a->root() + clean.mid(a->archivePath().length());
    }
    return path;
}

bool ArchiveManager::isWrapperDir(const QString &path) const {
    auto a = findByContainedPath(path);
    if(!a)
        return false;
    QString rel = relativePath(a->root(), path);
    return a->fileCount.value(rel, 0) == 0 && a->childDirs.value(rel).count() == 1;
}

bool ArchiveManager::hasFiles(const QString &path) const {
    auto a = findByContainedPath(path);
    return a && a->fileCount.value(relativePath(a->root(), path), 0) > 0;
}

QString ArchiveManager::skipWrapperDirs(QString path) const {
    while(isWrapperDir(path)) {
        auto a = findByContainedPath(path);
        path = path + "/" + *a->childDirs.value(relativePath(a->root(), path)).constBegin();
    }
    return path;
}

bool ArchiveManager::isListedFile(const QString &path) const {
    auto a = findByContainedPath(path);
    if(!a)
        return false;
    std::lock_guard<std::mutex> lock(a->shared->mutex);
    return a->shared->files.contains(relativePath(a->root(), path));
}

bool ArchiveManager::listDirectory(const QString &dirPath, bool recursive, QList<ArchiveEntry> &dirs, QList<ArchiveEntry> &files) const {
    auto a = findByContainedPath(dirPath);
    if(!a)
        return false;
    QString rel = relativePath(a->root(), dirPath);
    QString prefix = rel.isEmpty() ? QString() : rel + "/";
    if(!recursive) {
        for(const auto &name : a->childDirs.value(rel)) {
            ArchiveEntry e;
            e.name = name;
            e.path = dirPath + "/" + name;
            dirs << e;
        }
    }
    std::lock_guard<std::mutex> lock(a->shared->mutex);
    for(const auto &file : a->fileOrder) {
        if(!file.startsWith(prefix))
            continue;
        QString rest = file.mid(prefix.length());
        if(!recursive && rest.contains('/'))
            continue;
        const auto info = a->shared->files.value(file);
        ArchiveEntry e;
        e.name = rest.section('/', -1);
        e.path = a->root() + "/" + file;
        e.size = info.size;
        e.mtime = info.mtime;
        files << e;
    }
    return true;
}

// ---------------------------------------------------------------- open / close

QString ArchiveManager::open(const QString &_archivePath, QString &errorString) {
    if(!isEnabled()) {
        errorString = tr("Archive support is not available in this build.");
        return "";
    }
    QFileInfo fi(_archivePath);
    if(!fi.isFile() || !fi.isReadable()) {
        errorString = tr("Cannot read archive: ") + _archivePath;
        return "";
    }
    QString archivePath = QDir::cleanPath(fi.absoluteFilePath());

    // already open?
    for(const auto &a : mOpen) {
        if(a->archivePath().compare(archivePath, pathCase) == 0)
            return a->root();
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
            errorString = tr("Cannot create temporary folder for archive.");
            return "";
        }
    }
    // leftovers from an earlier run
    QDir(root).removeRecursively();
    if(!QDir().mkpath(root)) {
        errorString = tr("Cannot create temporary folder for archive.");
        return "";
    }

    auto a = std::make_unique<OpenArchive>();
    a->shared = std::make_shared<Shared>();
    a->shared->archivePath = archivePath;
    a->shared->root = root;
    // formats where any file can be reached without unpacking the ones before it
    a->shared->randomAccess = QStringList({ "zip", "cbz", "tar", "cbt" }).contains(extensionOf(archivePath));
    a->lock = std::move(lock);
    if(!readContents(*a, errorString)) {
        QDir(root).removeRecursively();
        a->lock->unlock();
        return "";
    }
    // create the folder tree now so it can be browsed right away
    for(auto it = a->childDirs.constBegin(); it != a->childDirs.constEnd(); ++it) {
        for(const auto &child : it.value())
            QDir().mkpath(root + "/" + (it.key().isEmpty() ? child : it.key() + "/" + child));
    }
    a->worker = std::thread(&ArchiveManager::extractAll, this, a->shared);
    QMutexLocker locker(&mOpenMutex);
    mOpen.push_back(std::move(a));
    return root;
}

void ArchiveManager::close(OpenArchive &a) {
    {
        std::lock_guard<std::mutex> lock(a.shared->mutex);
        a.shared->cancel = true;
    }
    a.shared->changed.notify_all();
    if(a.worker.joinable())
        a.worker.join();
    if(!QDir(a.root()).removeRecursively())
        qDebug() << "[ArchiveManager] could not fully remove" << a.root() << "(will retry on next start)";
    if(a.lock)
        a.lock->unlock();
}

void ArchiveManager::releaseUnused(const QString &currentDir) {
    std::vector<std::unique_ptr<OpenArchive>> closing;
    {
        QMutexLocker locker(&mOpenMutex);
        for(auto it = mOpen.begin(); it != mOpen.end();) {
            if(!isSameOrInside(currentDir, (*it)->root())) {
                closing.push_back(std::move(*it));
                it = mOpen.erase(it);
            } else {
                ++it;
            }
        }
    }
    for(auto &a : closing)
        close(*a);
}

// ---------------------------------------------------------------- thread safe queries

bool ArchiveManager::isPending(const QString &path) const {
    QString rel;
    auto shared = sharedFor(path, rel);
    if(!shared)
        return false;
    std::lock_guard<std::mutex> lock(shared->mutex);
    auto it = shared->files.constFind(rel);
    return it != shared->files.constEnd() && it->state != DONE;
}

qint64 ArchiveManager::listedMTime(const QString &path) const {
    QString rel;
    auto shared = sharedFor(path, rel);
    if(!shared)
        return -1;
    std::lock_guard<std::mutex> lock(shared->mutex);
    auto it = shared->files.constFind(rel);
    return it == shared->files.constEnd() ? -1 : it->mtime;
}

bool ArchiveManager::ensureExtracted(const QString &path) {
    QString rel;
    auto shared = sharedFor(path, rel);
    if(!shared)
        return true;
    std::unique_lock<std::mutex> lock(shared->mutex);
    auto it = shared->files.find(rel);
    if(it == shared->files.end())
        return QFileInfo::exists(path);
    if(it->state == DONE)
        return true;
    if(it->state == PENDING && shared->randomAccess) {
        // jump the queue
        it->state = IN_PROGRESS;
        lock.unlock();
        bool ok = extractOne(shared, rel);
        lock.lock();
        shared->files[rel].state = ok ? DONE : FAILED;
        lock.unlock();
        shared->changed.notify_all();
        return ok;
    }
    // unpacked by someone else (or has to wait for the background thread)
    shared->changed.wait(lock, [&] {
        auto s = shared->files.value(rel).state;
        return s == DONE || s == FAILED || shared->cancel;
    });
    return shared->files.value(rel).state == DONE;
}

// ---------------------------------------------------------------- libarchive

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

static struct archive *openReader(const QString &archivePath, bool &ok) {
    struct archive *a = archive_read_new();
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
#ifdef Q_OS_WIN32
    int r = archive_read_open_filename_w(a, reinterpret_cast<const wchar_t*>(archivePath.utf16()), 1 << 16);
#else
    int r = archive_read_open_filename(a, QFile::encodeName(archivePath).constData(), 1 << 16);
#endif
    ok = (r == ARCHIVE_OK);
    return a;
}
#endif

// Table of contents. Only entries qimgv can show are kept.
bool ArchiveManager::readContents(OpenArchive &oa, QString &errorString) const {
#ifndef USE_ARCHIVE
    Q_UNUSED(oa)
    errorString = tr("Archive support is not available in this build.");
    return false;
#else
    QRegularExpression supported(settings->supportedFormatsRegex(), QRegularExpression::CaseInsensitiveOption);
    bool opened;
    struct archive *a = openReader(oa.archivePath(), opened);
    if(!opened) {
        errorString = tr("Cannot open archive: ") + QString::fromUtf8(archive_error_string(a));
        archive_read_free(a);
        return false;
    }
    qint64 archiveTime = QFileInfo(oa.archivePath()).lastModified().toSecsSinceEpoch();
    struct archive_entry *entry;
    QString lastError;
    while(true) {
        int r = archive_read_next_header(a, &entry);
        if(r == ARCHIVE_EOF)
            break;
        if(r == ARCHIVE_WARN) {
            qDebug() << "[ArchiveManager]" << archive_error_string(a);
        } else if(r != ARCHIVE_OK) {
            lastError = QString::fromUtf8(archive_error_string(a));
            break; // the rest is unreadable
        }
        if(archive_entry_filetype(entry) != AE_IFREG)
            continue;
        QString relPath = sanitizeEntryPath(entryName(entry));
        if(relPath.isEmpty() || oa.shared->files.contains(relPath) || !supported.match(relPath.section('/', -1)).hasMatch())
            continue;
        FileInfo info;
        info.size = archive_entry_size(entry);
        info.mtime = archive_entry_mtime_is_set(entry) ? archive_entry_mtime(entry) : archiveTime;
        oa.shared->files.insert(relPath, info);
        oa.fileOrder << relPath;
        // register parent folders
        QString dir = relPath.contains('/') ? relPath.section('/', 0, -2) : QString();
        oa.fileCount[dir]++;
        while(!dir.isEmpty()) {
            QString parent = dir.contains('/') ? dir.section('/', 0, -2) : QString();
            oa.childDirs[parent].insert(dir.section('/', -1));
            dir = parent;
        }
    }
    archive_read_free(a);
    if(oa.fileOrder.isEmpty() && !lastError.isEmpty()) {
        errorString = tr("Cannot read archive: ") + lastError;
        qDebug() << "[ArchiveManager]" << oa.archivePath() << lastError;
        return false;
    }
    return true;
#endif
}

// Writes the current entry to disk. It goes under a temporary name first,
// so no one ever reads a half-written file.
bool ArchiveManager::extractEntry(Shared &shared, const QString &relPath, struct archive *a, struct archive_entry *entry, QString &error) {
#ifndef USE_ARCHIVE
    Q_UNUSED(shared) Q_UNUSED(relPath) Q_UNUSED(a) Q_UNUSED(entry) Q_UNUSED(error)
    return false;
#else
    Q_UNUSED(entry)
    qint64 mtime;
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        mtime = shared.files.value(relPath).mtime;
    }
    QString outPath = shared.root + "/" + relPath;
    QFile out(outPath + ".part");
    if(!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        error = out.errorString();
        return false;
    }
    QByteArray buffer(1 << 16, Qt::Uninitialized);
    bool ok = true;
    la_ssize_t n;
    while((n = archive_read_data(a, buffer.data(), buffer.size())) > 0) {
        if(shared.cancel) {
            ok = false;
            break;
        }
        if(out.write(buffer.constData(), n) != n) {
            ok = false;
            error = out.errorString();
            break;
        }
    }
    if(n < 0) {
        ok = false;
        error = QString::fromUtf8(archive_error_string(a)); // e.g. encrypted entry
    }
    if(ok)
        out.setFileTime(QDateTime::fromSecsSinceEpoch(mtime), QFileDevice::FileModificationTime);
    out.close();
    if(ok && out.rename(outPath))
        return true;
    out.remove();
    return false;
#endif
}

// Unpacks a single file out of order (random access formats only).
bool ArchiveManager::extractOne(std::shared_ptr<Shared> shared, const QString &relPath) {
#ifndef USE_ARCHIVE
    Q_UNUSED(shared) Q_UNUSED(relPath)
    return false;
#else
    bool opened;
    struct archive *a = openReader(shared->archivePath, opened);
    bool ok = false;
    QString error;
    struct archive_entry *entry;
    while(opened && !shared->cancel) {
        int r = archive_read_next_header(a, &entry);
        if(r != ARCHIVE_OK && r != ARCHIVE_WARN)
            break;
        if(archive_entry_filetype(entry) != AE_IFREG)
            continue;
        if(sanitizeEntryPath(entryName(entry)) == relPath) {
            ok = extractEntry(*shared, relPath, a, entry, error);
            break;
        }
    }
    if(!error.isEmpty())
        qDebug() << "[ArchiveManager]" << relPath << error;
    archive_read_free(a);
    return ok;
#endif
}

// Background thread: unpacks everything, skipping files that were already
// unpacked (or are being unpacked) by ensureExtracted().
void ArchiveManager::extractAll(std::shared_ptr<Shared> shared) {
#ifndef USE_ARCHIVE
    Q_UNUSED(shared)
#else
    bool opened;
    struct archive *a = openReader(shared->archivePath, opened);
    QString lastError;
    struct archive_entry *entry;
    while(opened && !shared->cancel) {
        int r = archive_read_next_header(a, &entry);
        if(r == ARCHIVE_EOF)
            break;
        if(r != ARCHIVE_OK && r != ARCHIVE_WARN) {
            lastError = QString::fromUtf8(archive_error_string(a));
            break;
        }
        if(archive_entry_filetype(entry) != AE_IFREG)
            continue;
        QString relPath = sanitizeEntryPath(entryName(entry));
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            auto it = shared->files.find(relPath);
            if(it == shared->files.end() || it->state != PENDING)
                continue; // not wanted, a duplicate name, or already handled
            it->state = IN_PROGRESS;
        }
        QString error;
        bool ok = extractEntry(*shared, relPath, a, entry, error);
        if(!ok && !error.isEmpty())
            lastError = error;
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->files[relPath].state = ok ? DONE : FAILED;
        }
        shared->changed.notify_all();
    }
    if(!opened)
        lastError = QString::fromUtf8(archive_error_string(a));
    archive_read_free(a);
    // anything still pending can't be reached any more; don't let anyone wait forever
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        for(auto &info : shared->files)
            if(info.state == PENDING)
                info.state = FAILED;
    }
    shared->changed.notify_all();
    if(!lastError.isEmpty() && !shared->cancel) {
        qDebug() << "[ArchiveManager]" << shared->archivePath << lastError;
        emit extractionFailed(shared->archivePath, tr("Some files could not be unpacked: ") + lastError);
    }
#endif
}
