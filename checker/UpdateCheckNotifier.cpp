#include "UpdateCheckNotifier.h"

#include "NotifierItem.h"

#include <QByteArray>
#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>

#include <KConfig>
#include <KConfigGroup>
#include <KLocalizedString>
#include <KNotification>
#include <KSharedConfig>

namespace Miryu {

// The state file remembers when the last "updates available" notification
// was shown, so the notification frequency configured in Miryu Software
// Center (daily / weekly / monthly) is honoured across sessions. Mirrored
// after Discover's discovernotifierstaterc (notifier/DiscoverNotifier.cpp).
static const QString kStateFileName = QStringLiteral("miryuchecknotifierrc");
static const QString kStateGroup = QStringLiteral("Global");
static const QString kLastNotificationKey = QStringLiteral("LastNotificationTime");

// Group of the shared Miryu configuration (the same file and group the
// software center itself uses — the main application runs with
// applicationName "miryu", hence the "miryurc" file name).
static const QString kMiryuConfigFile = QStringLiteral("miryurc");
static const QString kConfigGroup = QStringLiteral("General");
static const QString kNotifyFrequencyKey = QStringLiteral("updateNotifyFrequency");

// Safety timeout for both probes. `dnf5 check-update --refresh` and
// `flatpak update` both (re)download repository metadata, which can take a
// couple of minutes on a slow link; ten minutes is generous enough.
static constexpr int kProbeTimeoutMs = 10 * 60 * 1000;

UpdateCheckNotifier::UpdateCheckNotifier(QObject *parent)
    : QObject(parent)
{
}

UpdateCheckNotifier::~UpdateCheckNotifier()
{
    for (QProcess *p : {m_rpmProcess, m_flatpakProcess}) {
        if (p && p->state() != QProcess::NotRunning) {
            p->kill();
            p->waitForFinished(1000);
        }
    }
}

QString UpdateCheckNotifier::notificationIntervalSetting()
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig(kMiryuConfigFile);
    KConfigGroup group(config, kConfigGroup);
    const QString value = group.readEntry(kNotifyFrequencyKey, QStringLiteral("daily")).toLower();
    if (value == QLatin1String("weekly") || value == QLatin1String("monthly") ||
        value == QLatin1String("never"))
        return value;
    return QStringLiteral("daily");
}

QDateTime UpdateCheckNotifier::lastNotificationTime()
{
    KConfig stateConfig(kStateFileName, KConfig::SimpleConfig,
                        QStandardPaths::GenericStateLocation);
    KConfigGroup group(&stateConfig, kStateGroup);
    return group.readEntry(kLastNotificationKey, QDateTime());
}

bool UpdateCheckNotifier::shouldRunCheckNow()
{
    // "不通知" — the user opted out of update notifications entirely: do not
    // even probe the system (dnf5 --refresh / flatpak update cost network
    // traffic), the in-app checker of the software center remains available.
    const QString frequency = notificationIntervalSetting();
    if (frequency == QLatin1String("never"))
        return false;

    const QDateTime last = lastNotificationTime();
    if (!last.isValid())
        return true;

    qint64 intervalSeconds = 24 * 3600;                       // daily (default)
    if (frequency == QLatin1String("weekly"))
        intervalSeconds = 7 * 24 * 3600;
    else if (frequency == QLatin1String("monthly"))
        intervalSeconds = 30 * 24 * 3600;

    // Too soon since the previous notification — stay quiet for now.
    return last.addSecs(intervalSeconds) <= QDateTime::currentDateTimeUtc();
}

void UpdateCheckNotifier::start()
{
    runRpmProbe();
    runFlatpakProbe();

    // Watchdog: if a probe hangs (e.g. unreachable mirrors), treat it as
    // failed after the timeout and continue with whatever finished.
    QTimer *watchdog = new QTimer(this);
    watchdog->setSingleShot(true);
    connect(watchdog, &QTimer::timeout, this, [this]() {
        qWarning() << "Update probes timed out after" << (kProbeTimeoutMs / 1000) << "s";
        for (QProcess *p : {m_rpmProcess, m_flatpakProcess}) {
            if (p && p->state() != QProcess::NotRunning) {
                p->kill();
            }
        }
    });
    watchdog->start(kProbeTimeoutMs);
}

// ---------------------------------------------------------------------------
// Probes
// ---------------------------------------------------------------------------

static QProcessEnvironment probeEnvironment()
{
    // Force a C locale so both tools emit stable, parseable table output
    // (same trick FlatpakBackend uses for the GUI's flatpak invocations).
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C.UTF-8"));
    env.insert(QStringLiteral("LANG"), QStringLiteral("C.UTF-8"));
    return env;
}

void UpdateCheckNotifier::runRpmProbe()
{
    // Required check command: `dnf5 check-update --refresh --json`.
    // JSON is used instead of parsing the coloured human-readable table: its
    // obsoleting_packages entries contain the installed packages being
    // replaced, which lets us exclude same-version reinstall candidates.
    m_rpmProcess = new QProcess(this);
    m_rpmProcess->setProcessEnvironment(probeEnvironment());

    // Handle startup failures (dnf5 not installed) — otherwise the probe
    // would never finish and the checker would hang forever.
    connect(m_rpmProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            qWarning() << "dnf5 could not be started (not installed?)";
            m_rpmResult.count = -1;
            m_rpmResult.done = true;
            evaluateResults();
        }
    });

    connect(m_rpmProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &UpdateCheckNotifier::onProbeFinished);

    m_rpmProcess->start(QStringLiteral("dnf5"), QStringList{
        QStringLiteral("check-update"),
        QStringLiteral("--refresh"),
        QStringLiteral("--json"),
    });
}

void UpdateCheckNotifier::runFlatpakProbe()
{
    // Required check command: plain `flatpak update`. Run without a TTY:
    // flatpak prints the numbered update summary and then automatically
    // answers "n" to its own "Proceed with these changes …?" prompt
    // (flatpak_yes_no_prompt() returns FALSE when stdin/stdout is not a
    // terminal), so this probe is strictly read-only.
    m_flatpakProcess = new QProcess(this);
    m_flatpakProcess->setProcessEnvironment(probeEnvironment());

    connect(m_flatpakProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            qWarning() << "flatpak could not be started (not installed?)";
            m_flatpakResult.count = -1;
            m_flatpakResult.done = true;
            evaluateResults();
        }
    });

    connect(m_flatpakProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, &UpdateCheckNotifier::onProbeFinished);

    m_flatpakProcess->start(QStringLiteral("flatpak"), QStringList{
        QStringLiteral("update"),
    });
}

void UpdateCheckNotifier::onProbeFinished()
{
    auto *process = qobject_cast<QProcess *>(sender());
    if (!process)
        return;

    const QByteArray stdoutData = process->readAllStandardOutput();

    if (process == m_rpmProcess) {
        const int exitCode = process->exitCode();
        if (process->exitStatus() == QProcess::NormalExit && (exitCode == 0 || exitCode == 100)) {
            // With --json, dnf5 prints the result and returns before raising
            // its usual "updates available" exit code 100. Parse the JSON for
            // both exit 0 and 100 instead of treating exit 0 as no updates.
            m_rpmResult.count = parseDnf5CheckUpdateOutput(stdoutData);
            qInfo() << "dnf5 check-update finished, exit" << exitCode
                    << "updates:" << m_rpmResult.count;
        } else {
            qWarning() << "dnf5 check-update failed, exit" << exitCode
                       << QString::fromUtf8(process->readAllStandardError()).trimmed();
            m_rpmResult.count = -1;
        }
        m_rpmResult.done = true;
    } else if (process == m_flatpakProcess) {
        const int rows = parseFlatpakUpdateOutput(stdoutData);
        const int exitCode = process->exitCode();
        if (process->exitStatus() != QProcess::NormalExit) {
            m_flatpakResult.count = -1;
        } else if (exitCode == 0 || rows > 0) {
            // Exit 0 = "Nothing to do." (0 updates). A non-zero exit is also
            // the EXPECTED path when updates were listed: flatpak aborts the
            // transaction after answering "n" to its proceed prompt, in which
            // case the already-printed row count is authoritative.
            m_flatpakResult.count = rows;
        } else {
            qWarning() << "flatpak update failed, exit" << exitCode
                       << QString::fromUtf8(process->readAllStandardError()).trimmed();
            m_flatpakResult.count = -1;
        }
        m_flatpakResult.done = true;
    }

    evaluateResults();
}

void UpdateCheckNotifier::evaluateResults()
{
    if (!m_rpmResult.done || !m_flatpakResult.done)
        return;

    const int rpmCount = qMax(m_rpmResult.count, 0);
    const int flatpakCount = qMax(m_flatpakResult.count, 0);

    qInfo() << "Update check complete: rpm =" << rpmCount << "flatpak =" << flatpakCount;

    if (rpmCount > 0 || flatpakCount > 0) {
        notifyUpdates(rpmCount, flatpakCount);
        // Do not emit finished() yet: the process (and its tray entry) stays
        // resident while updates are pending. It exits when the user engages
        // (open center / start updates / notification action) or quits via
        // the tray menu.
    } else {
        Q_EMIT finished();
    }
}

// ---------------------------------------------------------------------------
// Notification
// ---------------------------------------------------------------------------

void UpdateCheckNotifier::notifyUpdates(int rpmCount, int flatpakCount)
{
    QString message;
    if (rpmCount > 0 && flatpakCount > 0) {
        message = i18n("%1 RPM package(s) and/or %2 Flatpak package(s) available for update",
                       rpmCount, flatpakCount);
    } else if (rpmCount > 0) {
        message = i18n("%1 RPM package(s) available for update", rpmCount);
    } else {
        message = i18n("%1 Flatpak package(s) available for update", flatpakCount);
    }

    qInfo() << "Showing update notification:" << message;

    // Remember "now" as the last notification time so the configured
    // notification frequency (daily / weekly / monthly) is honoured —
    // same approach as DiscoverNotifier::notifyAboutUpdates().
    {
        KConfig stateConfig(kStateFileName, KConfig::SimpleConfig,
                            QStandardPaths::GenericStateLocation);
        KConfigGroup group(&stateConfig, kStateGroup);
        group.writeEntry(kLastNotificationKey, QDateTime::currentDateTimeUtc());
        group.sync();
    }

    m_notification = KNotification::event(
        QStringLiteral("Update"),
        message,
        QString(),
        QStringLiteral("system-software-update"),
        KNotification::CloseOnTimeout,
        QStringLiteral("miryu-software-check"));
    // Keep the notification around (with its action button) until the user
    // interacts with it instead of letting the idle timeout discard it.
    m_notification->setHint(QStringLiteral("resident"), true);

    const QString viewAction = i18n("View Updates");
    const auto showUpdates = [this]() {
        // Grab the activation token before closing the notification (closing
        // may destroy it). Dismiss the popup immediately: it is "resident",
        // so otherwise it would linger in the notification area even though
        // the user already engaged with it. Deferred by one event loop turn
        // because this lambda runs from KNotificationAction::activated —
        // destroying the notification (and that action) mid-emission is not
        // safe.
        const QString token =
            m_notification ? m_notification->xdgActivationToken() : QString();
        QTimer::singleShot(0, this, &UpdateCheckNotifier::closeNotification);
        NotifierItem::launchSoftwareCenter(token, NotifierItem::LaunchMode::ShowUpdates);
        // The user engaged — give the async launch job a moment to flush its
        // DBus message, then take the tray entry (and this process) down.
        QTimer::singleShot(500, this, &UpdateCheckNotifier::finish);
    };

    if (auto *defaultAction = m_notification->addDefaultAction(viewAction))
        connect(defaultAction, &KNotificationAction::activated, this, showUpdates);
    if (auto *action = m_notification->addAction(viewAction))
        connect(action, &KNotificationAction::activated, this, showUpdates);

    // Keep the process (and its tray entry) alive while updates are pending.
    // The tray item offers: open the software center / start the updates /
    // quit. It only goes away when the user engages or quits explicitly.
    m_trayItem = new NotifierItem(message, this);
    connect(m_trayItem, &NotifierItem::quitRequested, this, &UpdateCheckNotifier::finish);
}

void UpdateCheckNotifier::closeNotification()
{
    // KNotification keeps the popup alive because of the "resident" hint;
    // close it explicitly so it never outlives the user's interaction.
    if (m_notification) {
        m_notification->close();
        m_notification = nullptr;
    }
}

void UpdateCheckNotifier::finish()
{
    closeNotification();
    Q_EMIT finished();
}

// ---------------------------------------------------------------------------
// Output parsing
// ---------------------------------------------------------------------------

QByteArray UpdateCheckNotifier::stripAnsiEscapes(const QByteArray &data)
{
    // Defensive: both tools colourise their output on a TTY; a QProcess pipe
    // normally disables colours, but strip any escape sequence anyway.
    static const QRegularExpression ansiPattern(QStringLiteral("\x1B\\[[0-9;]*[A-Za-z]"));
    QString text = QString::fromUtf8(data);
    text.remove(ansiPattern);
    return text.toUtf8();
}

/**
 * Counts updates in `dnf5 check-update --refresh --json` output.
 *
 * dnf5 normalizes the section headings to lower-case JSON keys with
 * underscores ("upgrades" and "obsoleting_packages"). Every obsoleting
 * candidate contains an "obsoletes" array with the installed packages it
 * replaces. If one of those packages has the same name, architecture and EVR
 * as the candidate, the candidate is available for reinstall of the identical
 * version (color_list_available_reinstall), not for upgrade, so it is excluded.
 * A candidate that replaces a different package or a different version remains
 * a genuine update.
 *
 * Returns -1 when the output is not a valid JSON object, marking the RPM probe
 * as failed instead of inventing an update count from unparsed text.
 */
int UpdateCheckNotifier::parseDnf5CheckUpdateOutput(const QByteArray &output)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(output, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        qWarning() << "Cannot parse dnf5 check-update JSON:"
                   << parseError.errorString();
        return -1;
    }

    const QJsonObject root = document.object();
    int count = root.value(QLatin1String("upgrades")).toArray().size();

    const QJsonArray obsoleting = root.value(QLatin1String("obsoleting_packages")).toArray();
    for (const QJsonValue &value : obsoleting) {
        const QJsonObject candidate = value.toObject();
        const QString name = candidate.value(QLatin1String("name")).toString();
        const QString arch = candidate.value(QLatin1String("arch")).toString();
        const QString evr = candidate.value(QLatin1String("evr")).toString();

        bool reinstallOnly = false;
        const QJsonArray obsoletes = candidate.value(QLatin1String("obsoletes")).toArray();
        for (const QJsonValue &obsoletedValue : obsoletes) {
            const QJsonObject installed = obsoletedValue.toObject();
            if (installed.value(QLatin1String("name")).toString() == name
                && installed.value(QLatin1String("arch")).toString() == arch
                && installed.value(QLatin1String("evr")).toString() == evr) {
                reinstallOnly = true;
                break;
            }
        }
        if (!reinstallOnly)
            ++count;
    }

    return count;
}

/**
 * Counts the numbered rows of the summary table printed by `flatpak update`,
 * e.g.:
 *
 *   Update summary:
 *       1.   Blender   org.blender.Blender   x86_64   stable   u   flathub   250.4 MB
 *       2.   GIMP      org.gimp.GIMP         x86_64   stable   u   flathub   120.1 MB
 *
 * Rows always start with "<n>." regardless of flatpak version; with several
 * installations flatpak prints one table per installation, which the row
 * numbering covers as well.
 */
int UpdateCheckNotifier::parseFlatpakUpdateOutput(const QByteArray &output)
{
    static const QRegularExpression rowPattern(QStringLiteral("^\\s*\\d+\\.\\s"));

    const QStringList lines = QString::fromUtf8(stripAnsiEscapes(output))
                                  .split(QLatin1Char('\n'), Qt::SkipEmptyParts);

    int count = 0;
    for (const QString &line : lines) {
        if (rowPattern.match(line).hasMatch())
            ++count;
    }
    return count;
}

}
