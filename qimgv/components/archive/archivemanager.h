#pragma once

#include <QString>
#include <QStringList>
#include <QRegularExpression>
#include <memory>
#include <vector>

class QLockFile;

// Lets qimgv browse archives (zip, cbz, rar, 7z, ...) like folders.
//
// Everything else in qimgv (loaders, thumbnailer, exif, video player)
// works on real files, so an opened archive is unpacked into a folder
// inside the cache dir and the rest of the app simply browses that folder.
// This class keeps track of which temporary folder belongs to which archive,
// translates between the two kinds of paths, and cleans up afterwards.
//
// Paths:
//   archive path  - the archive file itself     D:/pics/comic.cbz
//   extract root  - where it is unpacked         <cache>/archives/<hash>
//   display path  - what the user sees           D:/pics/comic.cbz/chapter1/01.jpg
class ArchiveManager {
public:
    ArchiveManager();
    ~ArchiveManager();

    // true if qimgv was built with libarchive
    static bool isEnabled();
    // extension check only (fast; used while listing directories)
    static bool isArchive(const QString &path);
    static QStringList archiveExtensions();

    // Unpacks the archive (or reuses it if it is already open) and returns
    // the folder it was unpacked into. Returns "" on failure, with a
    // human readable message in errorString.
    QString open(const QString &archivePath, QString &errorString);

    // Removes every unpacked archive that `currentDir` is not inside of.
    // Pass "" to remove all of them.
    void releaseUnused(const QString &currentDir);

    // true if path is inside one of the unpacked archives
    bool isInsideArchive(const QString &path) const;
    // archive file that contains path, or "" if path isn't inside one
    QString archivePathFor(const QString &path) const;
    // extract root that contains path, or ""
    QString extractRootFor(const QString &path) const;

    // <extract root>/a/b.jpg  ->  D:/pics/comic.cbz/a/b.jpg  (other paths unchanged)
    QString toDisplayPath(const QString &path) const;
    // D:/pics/comic.cbz/a/b.jpg  ->  <extract root>/a/b.jpg  (other paths unchanged)
    QString fromDisplayPath(const QString &path) const;

private:
    struct OpenArchive {
        QString archivePath;
        QString root;
        std::unique_ptr<QLockFile> lock;
    };
    std::vector<OpenArchive> mOpen;

    QString baseDir() const;
    void removeStaleDirs();
    static void removeDir(OpenArchive &a);
    const OpenArchive *findByContainedPath(const QString &path) const;
    static bool isSameOrInside(const QString &path, const QString &dir);
    bool extract(const QString &archivePath, const QString &destDir, QString &errorString) const;
    static QString sanitizeEntryPath(const QString &entryPath);
};
