#include "core/Backend.h"
#include "ui/MainWindow.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDebug>
#include <QTimer>
#include <QFileInfo>
#include <QStringList>
#include <QIcon>
#include <QUrl>
#include <QElapsedTimer>
#include <QSocketNotifier>
#include <QThread>

#include <KAboutData>
#include <KLocalizedString>
#include <KCrash>
#include <KDBusService>
#include <KMessageBox>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

namespace {

volatile sig_atomic_t g_signalWriteFd = -1;

void handleTerminationSignal(int signalNumber)
{
    const int savedErrno = errno;
    if (g_signalWriteFd >= 0) {
        const char value = static_cast<char>(signalNumber);
        const ssize_t result = ::write(static_cast<int>(g_signalWriteFd), &value, 1);
        (void)result;
    }
    errno = savedErrno;
}

void installTerminationSignalHandlers(QCoreApplication &app)
{
    int signalFds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, signalFds) != 0) {
        qWarning() << "Could not install termination signal handlers:" << std::strerror(errno);
        return;
    }

    const int readFd = signalFds[0];
    const int writeFd = signalFds[1];
    g_signalWriteFd = writeFd;

    // The POSIX handler only writes one byte. All Qt cleanup runs later in the
    // normal event loop, where it is safe to stop processes and close D-Bus.
    auto *notifier = new QSocketNotifier(readFd, QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app,
                     [&app, notifier, readFd]() {
        notifier->setEnabled(false);
        char value;
        while (::read(readFd, &value, 1) == 1) {
        }
        app.quit();
    });

    struct sigaction action {};
    action.sa_handler = handleTerminationSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    for (const int signalNumber : {SIGINT, SIGTERM, SIGHUP}) {
        if (::sigaction(signalNumber, &action, nullptr) != 0)
            qWarning() << "Could not handle signal" << signalNumber << ':' << std::strerror(errno);
    }

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [readFd, writeFd]() {
        g_signalWriteFd = -1;
        ::close(readFd);
        ::close(writeFd);
    });
}

void terminateUnresponsivePreviousInstance()
{
    const QString serviceName = QStringLiteral("org.miryugaming.PackageManager");
    const QDBusConnection bus = QDBusConnection::sessionBus();
    QDBusConnectionInterface *busInterface = bus.interface();
    if (!bus.isConnected() || !busInterface || !busInterface->isServiceRegistered(serviceName))
        return;

    const QDBusMessage ping = QDBusMessage::createMethodCall(
        serviceName, QStringLiteral("/"), QStringLiteral("org.freedesktop.DBus.Peer"),
        QStringLiteral("Ping"));
    const QDBusMessage reply = bus.call(ping, QDBus::Block, 2000);
    const bool timedOut = reply.type() == QDBusMessage::InvalidMessage ||
        (reply.type() == QDBusMessage::ErrorMessage &&
         (reply.errorName() == QStringLiteral("org.freedesktop.DBus.Error.NoReply") ||
          reply.errorName() == QStringLiteral("org.freedesktop.DBus.Error.Timeout")));
    if (!timedOut)
        return;

    const QDBusReply<uint> pidReply = busInterface->servicePid(serviceName);
    if (!pidReply.isValid())
        return;
    const uint ownerPid = pidReply.value();
    if (ownerPid == 0 || ownerPid == static_cast<uint>(::getpid()))
        return;

    qWarning() << "Previous Miryu Software Center instance is unresponsive; stopping PID"
               << ownerPid;
    const pid_t pid = static_cast<pid_t>(ownerPid);
    if (::kill(pid, SIGTERM) != 0 && errno != ESRCH) {
        qWarning() << "Could not terminate previous instance:" << std::strerror(errno);
        return;
    }

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 2000) {
        if (!busInterface->isServiceRegistered(serviceName))
            return;
        QThread::msleep(50);
    }

    // Re-check the owner before SIGKILL so a process that exited and whose PID
    // was reused cannot be signalled accidentally.
    const QDBusReply<uint> currentPid = busInterface->servicePid(serviceName);
    if (!currentPid.isValid() || currentPid.value() != ownerPid)
        return;
    if (::kill(pid, SIGKILL) != 0 && errno != ESRCH) {
        qWarning() << "Could not kill previous instance:" << std::strerror(errno);
        return;
    }

    timer.restart();
    while (timer.elapsed() < 1000 && busInterface->isServiceRegistered(serviceName))
        QThread::msleep(50);
}

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("miryu"));
    app.setOrganizationName(QStringLiteral("miryu"));
    app.setApplicationDisplayName(QStringLiteral("Miryu Software Center"));
    app.setApplicationVersion(QStringLiteral("45.0.1"));
    app.setDesktopFileName(QStringLiteral("org.miryugaming.PackageManager"));

    // Set the translation domain so i18n() calls find the compiled .mo files.
    KLocalizedString::setApplicationDomain(QByteArrayLiteral("miryu-software-center"));

    KCrash::initialize();

    KAboutData aboutData(
        QStringLiteral("miryu"),
        i18n("Miryu Software Center"),
        QStringLiteral("45.0.1"),
        i18n("A modern RPM package manager powered by dnf5daemon, built with Qt6 and KDE Frameworks 6."),
        KAboutLicense::GPL_V3,
        QStringLiteral("© 2027 KairikiFedora © 2027 MiryuGaming"),
        QString(),
        QStringLiteral("https://github.com/evernightvista/miryu-package-manager"),
        QStringLiteral("https://github.com/evernightvista/miryu-package-manager/issues"));

    aboutData.addAuthor(QStringLiteral("KairikiFedora"), QString(),
                        QStringLiteral("13278297951@sina.cn"));
    aboutData.addAuthor(QStringLiteral("MiryuGaming"), QString(),
                        QStringLiteral("3479026736@qq.com"));
    aboutData.addAuthor(QStringLiteral("Farna Herry"), QString(),
                        QStringLiteral("farna_herry@163.com"));
    aboutData.addAuthor(QStringLiteral("jtgg114514"), QString(),
                        QStringLiteral("jtgg114514@outlook.com"));

    KAboutData::setApplicationData(aboutData);

    // Set the application window icon so the window title and the about dialog
    // (which uses the application icon) display a proper software-install icon.
    app.setWindowIcon(QIcon::fromTheme(QStringLiteral("miryu-package-manager")));

    QCommandLineParser parser;
    aboutData.setupCommandLine(&parser);

    // Add option for installing local RPM files
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("install"), QStringLiteral("i")},
        i18n("Install the specified RPM file(s)")));

    // Used by the miryu-software-check tray item ("Start Updates"): open the
    // updates page and automatically queue + apply every available update.
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("update"), QStringLiteral("u")},
        i18n("Open the updates page and start updating")));

    // Used by the miryu-software-check tray item (tray icon click and the
    // notification's "View Updates" action): open the updates page only.
    parser.addOption(QCommandLineOption(
        QStringList{QStringLiteral("show-updates"), QStringLiteral("U")},
        i18n("Open the updates page")));

    // Positional arguments: RPM files to install
    parser.addPositionalArgument(QStringLiteral("files"),
        i18n("RPM package files to install"), QStringLiteral("[files...]"));

    parser.process(app);
    aboutData.processCommandLine(&parser);

    installTerminationSignalHandlers(app);

    // KDBusService::Unique forwards a launch to an existing owner. If a crash
    // or a blocked event loop left that owner behind, the new instance would
    // otherwise disappear without ever showing a window. Only a D-Bus owner
    // that fails a Peer.Ping is terminated; a healthy instance is activated.
    terminateUnresponsivePreviousInstance();

    // Single instance
    KDBusService service(KDBusService::Unique);

    // Extract existing, locally-accessible .rpm file paths from a list of
    // command-line arguments / file names (shared by the first-launch path
    // and the single-instance activation path below).
    auto collectRpmFiles = [](const QStringList &arguments) {
        QStringList rpmFiles;
        for (const QString &arg : arguments) {
            QFileInfo fi(arg);
            if (fi.exists() && fi.suffix().compare(QStringLiteral("rpm"), Qt::CaseInsensitive) == 0) {
                rpmFiles.append(fi.absoluteFilePath());
            }
        }
        return rpmFiles;
    };

    // Collect RPM files from positional arguments
    QStringList rpmFiles = collectRpmFiles(parser.positionalArguments());

    // Initialize backend
    Miryu::Backend backend;

    if (!backend.initialize()) {
        QString detail = backend.lastError();
        QString msg = i18n("Failed to connect to dnf5daemon-server.\n\n"
                           "Please ensure the dnf5daemon-server service is running:\n\n"
                           "  systemctl start dnf5daemon-server\n\n"
                           "If you don't have it installed, install it with:\n"
                           "  dnf install dnf5daemon-server");
        if (!detail.isEmpty()) {
            msg += QStringLiteral("\n\n") + i18n("D-Bus error details:") +
                   QStringLiteral("\n") + detail;
        }
        KMessageBox::error(nullptr, msg, i18n("Connection Error"));
        return 1;
    }

    Miryu::MainWindow window(&backend);
    QObject::connect(&app, &QCoreApplication::aboutToQuit,
                     &window, &Miryu::MainWindow::prepareForQuit);
    window.show();

    // Load initial data after window is shown
    QTimer::singleShot(100, &window, &Miryu::MainWindow::loadInitialData);

    // If RPM files were passed, install them after the window is shown
    if (!rpmFiles.isEmpty()) {
        QTimer::singleShot(200, [&window, rpmFiles]() {
            window.installLocalRpmFiles(rpmFiles);
        });
    }

    // "开始更新" entry point (miryu-software-check tray menu / --update
    // option): open the updates page and start the update flow once the
    // update list has loaded.
    if (parser.isSet(QStringLiteral("update"))) {
        QTimer::singleShot(200, &window, &Miryu::MainWindow::startUpdateFlow);
    }

    // "查看更新" entry point (tray icon click / notification action /
    // --show-updates option): open the updates page only.
    if (parser.isSet(QStringLiteral("show-updates"))) {
        QTimer::singleShot(200, &window, &Miryu::MainWindow::showUpdatesPage);
    }

    // Single-instance activation: when the main window is ALREADY open and the
    // user double-clicks an RPM file (or picks "Open with" in the file
    // manager), KDBusService::Unique delivers the new command line to this
    // running instance instead of launching a second one. Without this handler
    // the request was silently dropped — raise the window and react with the
    // dnf5 transaction summary for the received RPM file(s).
    auto handleActivation = [&window, collectRpmFiles](const QStringList &arguments) {
        // Bring the existing window to the foreground so the reaction is
        // visible even if it was minimized or hidden behind other windows.
        window.show();
        window.raise();
        window.activateWindow();

        // A running checker asked to start the updates (tray "Start Updates").
        if (arguments.contains(QStringLiteral("--update"))) {
            window.startUpdateFlow();
            return;
        }

        // Tray icon click / notification "View Updates" action: only show
        // the updates page.
        if (arguments.contains(QStringLiteral("--show-updates"))) {
            window.showUpdatesPage();
            return;
        }

        const QStringList files = collectRpmFiles(arguments);
        if (!files.isEmpty())
            window.installLocalRpmFiles(files);
    };
    QObject::connect(&service, &KDBusService::activateRequested, &app, handleActivation);

    // KIO / file managers may deliver "open" requests as a URL list instead
    // of command-line arguments. KF6's KDBusService::openRequested takes
    // const QList<QUrl>& (there is no separate openUrlRequested signal).
    QObject::connect(&service, &KDBusService::openRequested, &app,
                     [&window](const QList<QUrl> &urls) {
                         window.show();
                         window.raise();
                         window.activateWindow();

                         QStringList files;
                         for (const QUrl &url : urls) {
                             if (url.isLocalFile())
                                 files.append(url.toLocalFile());
                         }
                         if (!files.isEmpty())
                             window.installLocalRpmFiles(files);
                     });

    return app.exec();
}
