#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QHash>
#include <QSet>
#include <QMutex>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class QLockFile;
struct archive;
struct archive_entry;

struct ArchiveEntry {
    QString path;   // full path inside the extract root
    QString name;
    qint64 size = 0;
    qint64 mtime = 0; // seconds since epoch
};

// Lets qimgv browse archives (zip, cbz, rar, 7z, ...) like folders.
//
// Everything else in qimgv (loaders, thumbnailer, exif, video player)
// works on real files, so an archive is unpacked into a folder inside the
// cache dir and the rest of the app browses that folder.
//
// To keep this fast:
//  - open() only reads the archive's table of contents (zip and 7z keep an
//    index, rar/tar are skipped through) and creates the folder tree.
//    Folder listings come from that table, so every file is visible at once.
//  - A background thread unpacks everything in archive order.
//  - Whoever needs a file that isn't unpacked yet (image loader,
//    thumbnailer) calls ensureExtracted(). For zip/cbz/tar that file is
//    unpacked right away, out of order. For formats that must be read front
//    to back (7z, rar) it waits for the background thread.
//
// Paths:
//   archive path  - the archive file itself     D:/pics/comic.cbz
//   extract root  - where it is unpacked         <cache>/archives/<hash>
//   display path  - what the user sees           D:/pics/comic.cbz/chapter1/01.jpg
class ArchiveManager : public QObject {
    Q_OBJECT
public:
    ArchiveManager();
    ~ArchiveManager();

    // the instance owned by Core (nullptr if none)
    static ArchiveManager *instance();

    // true if qimgv was built with libarchive
    static bool isEnabled();
    // extension check only (fast; used while listing directories)
    static bool isArchive(const QString &path);
    static QStringList archiveExtensions();
    // true for anything inside <cache>/archives
    static bool isExtractPath(const QString &path);

    // Opens the archive (or reuses it if it is already open) and returns the
    // folder it is unpacked into. Returns "" on failure, with a human
    // readable message in errorString.
    QString open(const QString &archivePath, QString &errorString);

    // Removes every unpacked archive that `currentDir` is not inside of.
    // Pass "" to remove all of them.
    void releaseUnused(const QString &currentDir);

    // Folder listing from the table of contents
    bool listDirectory(const QString &dirPath, bool recursive, QList<ArchiveEntry> &dirs, QList<ArchiveEntry> &files) const;
    // true if path is a file in an open archive (unpacked yet or not)
    bool isListedFile(const QString &path) const;

    // --- thread safe ---
    // Blocks until the file is on disk. Returns false if it can't be
    // unpacked or the archive was closed meanwhile. Paths outside archives
    // return true immediately.
    bool ensureExtracted(const QString &path);
    // true if path is in an open archive and not on disk yet
    bool isPending(const QString &path) const;
    // modification time stored in the archive (seconds), -1 if unknown
    qint64 listedMTime(const QString &path) const;
    // --------------------

    bool isInsideArchive(const QString &path) const;
    QString archivePathFor(const QString &path) const;
    QString extractRootFor(const QString &path) const;

    // A folder inside an archive that holds nothing but one other folder
    // (very common: comic.zip/Comic/...).
    bool isWrapperDir(const QString &path) const;
    // true if the table of contents lists files directly in path
    bool hasFiles(const QString &path) const;
    // follows wrapper folders down from path
    QString skipWrapperDirs(QString path) const;

    // <extract root>/a/b.jpg  ->  D:/pics/comic.cbz/a/b.jpg  (other paths unchanged)
    QString toDisplayPath(const QString &path) const;
    // D:/pics/comic.cbz/a/b.jpg  ->  <extract root>/a/b.jpg  (other paths unchanged)
    QString fromDisplayPath(const QString &path) const;

signals:
    // emitted from a worker thread; connect normally (queued automatically)
    void extractionFailed(QString archivePath, QString errorString);

private:
    enum FileState { PENDING, IN_PROGRESS, DONE, FAILED };
    struct FileInfo {
        qint64 size = 0;
        qint64 mtime = 0;
        FileState state = PENDING;
    };
    // shared with the worker thread and with threads waiting in ensureExtracted()
    struct Shared {
        QString archivePath, root;
        bool randomAccess = false;
        std::mutex mutex;
        std::condition_variable changed;
        QHash<QString, FileInfo> files; // relative path -> info
        std::atomic_bool cancel { false };
    };
    struct OpenArchive {
        std::shared_ptr<Shared> shared;
        std::unique_ptr<QLockFile> lock;
        QStringList fileOrder;                   // relative paths, archive order
        QHash<QString, int> fileCount;           // dir -> number of files directly inside
        QHash<QString, QSet<QString>> childDirs; // dir -> names of folders inside
        std::thread worker;
        QString archivePath() const { return shared->archivePath; }
        QString root() const { return shared->root; }
    };
    std::vector<std::unique_ptr<OpenArchive>> mOpen;
    mutable QMutex mOpenMutex; // guards mOpen against the thread safe functions

    static QString baseDir();
    void removeStaleDirs();
    static void close(OpenArchive &a);
    const OpenArchive *findByContainedPath(const QString &path) const;
    std::shared_ptr<Shared> sharedFor(const QString &path, QString &relPath) const;
    static bool isSameOrInside(const QString &path, const QString &dir);
    static QString relativePath(const QString &root, const QString &path);
    static QString sanitizeEntryPath(const QString &entryPath);
    bool readContents(OpenArchive &a, QString &errorString) const;
    void extractAll(std::shared_ptr<Shared> shared);
    static bool extractEntry(Shared &shared, const QString &relPath, struct archive *a, struct archive_entry *entry, QString &error);
    static bool extractOne(std::shared_ptr<Shared> shared, const QString &relPath);
};
