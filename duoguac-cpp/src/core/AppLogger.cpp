#include "core/AppLogger.h"

#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>

#include <cstdio>
#include <cstring>

#ifdef Q_OS_UNIX
#include <csignal>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace duoguac {

namespace {

constexpr qint64 kMaxLogBytes = 512 * 1024;

QMutex g_logMutex;
QString g_logFilePath;

#ifdef Q_OS_UNIX
int g_crashFd = -1;

void writeStrSafe(int fd, const char* s)
{
    if (fd >= 0 && s != nullptr) {
        const ssize_t ignored = ::write(fd, s, std::strlen(s));
        Q_UNUSED(ignored);
    }
}

void crashSignalHandler(int sig)
{
    if (g_crashFd >= 0) {
        writeStrSafe(g_crashFd, "\n=== CRASH SIGNAL ");
        switch (sig) {
        case SIGSEGV:
            writeStrSafe(g_crashFd, "SIGSEGV (11)");
            break;
        case SIGABRT:
            writeStrSafe(g_crashFd, "SIGABRT (6)");
            break;
        case SIGBUS:
            writeStrSafe(g_crashFd, "SIGBUS (7)");
            break;
        case SIGFPE:
            writeStrSafe(g_crashFd, "SIGFPE (8)");
            break;
        default:
            writeStrSafe(g_crashFd, "UNKNOWN");
            break;
        }
        writeStrSafe(g_crashFd, " ===\n");
        void* frames[64];
        const int count = ::backtrace(frames, 64);
        ::backtrace_symbols_fd(frames, count, g_crashFd);
        writeStrSafe(g_crashFd, "=== END BACKTRACE ===\n");
    }
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
#endif

const char* levelLabel(QtMsgType type) noexcept
{
    switch (type) {
    case QtDebugMsg:
        return "DBG";
    case QtInfoMsg:
        return "INF";
    case QtWarningMsg:
        return "WRN";
    case QtCriticalMsg:
        return "CRT";
    case QtFatalMsg:
        return "FTL";
    }
    return "LOG";
}

void qtMessageHandler(QtMsgType type, const QMessageLogContext& ctx, const QString& msg)
{
    Q_UNUSED(ctx);
    const QByteArray line = QStringLiteral("%1 [%2] %3\n")
                                .arg(
                                    QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
                                    QLatin1String(levelLabel(type)),
                                    msg)
                                .toUtf8();

    {
        QMutexLocker lock(&g_logMutex);
        if (!g_logFilePath.isEmpty()) {
            QFile file(g_logFilePath);
            if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
                file.write(line);
                file.flush();
            }
        }
        if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
            std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stderr);
            std::fflush(stderr);
        }
    }

    if (type == QtFatalMsg) {
        std::abort();
    }
}

} // namespace

QString AppLogger::logFilePath()
{
    const QString baseDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return QDir(baseDir).filePath(QStringLiteral("duoguac.log"));
}

void AppLogger::install()
{
    const QString path = logFilePath();
    const QFileInfo info(path);
    if (!info.dir().mkpath(QStringLiteral("."))) {
        return;
    }

    if (info.exists() && info.size() > kMaxLogBytes) {
        const QString rotated = path + QStringLiteral(".1");
        QFile::remove(rotated);
        QFile::rename(path, rotated);
    }

    {
        QMutexLocker lock(&g_logMutex);
        g_logFilePath = path;
    }

#ifdef Q_OS_UNIX
    const QByteArray encoded = QFile::encodeName(path);
    g_crashFd = ::open(encoded.constData(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = crashSignalHandler;
    sa.sa_flags = SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
#endif

    qInstallMessageHandler(qtMessageHandler);
    qInfo("DuoGuac starting; log=%s", qPrintable(path));
}

} // namespace duoguac
