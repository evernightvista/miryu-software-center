#include "TransactionManager.h"

#include <QDebug>
#include <QMetaObject>
#include <KLocalizedString>

namespace Miryu {

namespace {

bool reportsAlreadyInstalled(const QStringList &problems)
{
    for (const QString &problem : problems) {
        if (problem.contains(QStringLiteral("already installed"), Qt::CaseInsensitive))
            return true;
    }
    return false;
}

bool transactionRequiresOffline(const QVariantList &transactionItems)
{
    for (const auto &item : transactionItems) {
        const QVariantList parts = item.toList();
        if (parts.size() < 5)
            continue;
        if (parts[0].toString().compare(QStringLiteral("Package"), Qt::CaseInsensitive) != 0)
            continue;
        if (parts[1].toString().compare(QStringLiteral("Reason Change"), Qt::CaseInsensitive) == 0)
            continue;

        const QVariantMap package = parts[4].toMap();
        if (package.value(QStringLiteral("name")).toString() == QStringLiteral("dnf5daemon-server"))
            return true;
    }
    return false;
}

}

bool TransactionManager::hasBrokenDependencyProblems(const QStringList &problems)
{
    // libdnf5 formats solver failures as "Problem: <description>". A genuine
    // broken dependency mentions unsatisfiable requires, conflicts, or missing
    // providers. Benign resolve logs (e.g. "package already installed" hints,
    // "not found" for optional weak deps) do not contain these markers, so
    // this check only trips on real dependency breakage — matching the
    // "Problem: installed package X requires Y, but none of the providers can
    // be installed" text seen when an upgrade would leave a dependent package
    // unsatisfied.
    static const QStringList keywords = {
        QStringLiteral("requires"),
        QStringLiteral("cannot install both"),
        QStringLiteral("no provider"),
        QStringLiteral("none of the providers"),
        QStringLiteral("conflict"),
        QStringLiteral("conflicting"),
        QStringLiteral("broken dependency"),
        QStringLiteral("problem with installed package"),
        QStringLiteral("cannot install the best update candidate"),
    };
    for (const QString &p : problems) {
        const QString lower = p.toLower();
        if (!lower.contains(QStringLiteral("problem:")))
            continue;
        for (const QString &kw : keywords) {
            if (lower.contains(kw))
                return true;
        }
    }
    return false;
}

TransactionManager::TransactionManager(Dnf5DaemonClient *client, QObject *parent)
    : QObject(parent)
    , m_client(client)
{
}

void TransactionManager::loadRepositories()
{
    m_repos = m_client->repoList();
    m_repoPriorities.clear();
    for (const auto &repo : m_repos) {
        if (repo.enabled)
            m_repoPriorities[repo.id] = repo.priority;
    }
}

void TransactionManager::fetchInstalledEvr()
{
    m_installedEvr.clear();
    QStringList attrs = {QStringLiteral("name"), QStringLiteral("arch"), QStringLiteral("evr")};
    QList<Package> installed = m_client->packageList({QStringLiteral("*")}, attrs, PackageFilter::Installed);
    for (const auto &pkg : installed) {
        m_installedEvr[pkg.na()] = pkg.evr();
    }
}

QList<Package> TransactionManager::filterUpdates(const QList<Package> &updates,
                                                  const QList<Package> &obsoletes)
{
    // Make sure we know the currently installed EVR per name+arch so we can
    // discard candidates that do not actually represent an upgrade (e.g. an
    // obsoletes entry that returned the already-installed old version instead
    // of the replacing candidate).
    if (m_installedEvr.isEmpty())
        fetchInstalledEvr();

    // Merge upgrades and obsoletes first. Obsoletes represent packages that
    // are being replaced across repositories (e.g. steam moving from
    // rpmfusion-nonfree-updates-testing to terra); without merging them the
    // update list silently drops these cross-repository replacements.
    QList<Package> merged = updates;
    merged += obsoletes;

    // Group by name+arch so that different architectures of the same package
    // (e.g. steam.x86_64 and steam-arch-transition.noarch) are kept separately,
    // while multiple repository candidates for the same name+arch are
    // de-duplicated by keeping the best one (highest repo priority, then
    // highest EVR).
    QHash<QString, QList<Package>> byNa;
    for (const auto &pkg : merged) {
        // Skip candidates that are not newer than what is already installed
        // for this name+arch — they are not real updates.
        const QString installedEvr = m_installedEvr.value(pkg.na());
        if (!installedEvr.isEmpty() && !(pkg.evr() > installedEvr))
            continue;
        byNa[pkg.na()].append(pkg);
    }

    QList<Package> result;
    for (const auto &na : byNa.keys()) {
        auto &pkgs = byNa[na];
        int minPriority = 99;
        for (const auto &p : pkgs)
            minPriority = qMin(minPriority, m_repoPriorities.value(p.repo, 99));

        QString bestEvr;
        Package bestPkg;
        for (const auto &p : pkgs) {
            if (m_repoPriorities.value(p.repo, 99) == minPriority) {
                if (bestEvr.isEmpty() || p.evr() > bestEvr) {
                    bestEvr = p.evr();
                    bestPkg = p;
                }
            }
        }
        if (!bestPkg.name.isEmpty())
            result.append(bestPkg);
    }
    return result;
}

bool TransactionManager::buildTransactions(const QList<Package> &packages, const TransactionOptions &opts)
{
    // Drop the daemon's in-memory base (and thus its repo sack) before
    // building the goal. For upgrade queues buildTransaction() has already
    // called readAllRepos() to sync the on-disk system cache; reset() here
    // forces the subsequent fill_sack() inside resolve() to reload from that
    // fresh cache instead of reusing a stale startup sack. Without this the
    // daemon could resolve only a subset of the queued upgrades — e.g. 71
    // queued upgrades collapsing to 13 in the transaction summary. reset()
    // itself does no network I/O; the cache reload inside fill_sack() reads
    // from disk.
    m_client->resetSession();

    // Clear any goal left over from a previous buildTransaction() /
    // runTransaction() call so the new package specs do not accumulate on
    // top of the old ones.
    m_client->resetGoal();

    QStringList toInstall, toUpdate, toRemove, toDowngrade, toReinstall, toDistroSync;

    if (opts.command == TransactionCommand::IsFile) {
        for (const auto &pkg : packages)
            toInstall.append(pkg.name);
        return m_client->install(toInstall);
    }

    if (opts.command == TransactionCommand::SystemUpgrade) {
        QVariantMap options;
        options[QStringLiteral("mode")] = opts.parameter.isEmpty() ? QStringLiteral("distrosync") : opts.parameter;
        return m_client->systemUpgrade(options);
    }

    if (opts.command == TransactionCommand::SystemDistroSync) {
        if (!m_installedEvr.isEmpty())
            fetchInstalledEvr();
        for (const auto &pkg : packages)
            toDistroSync.append(pkg.name);
        return m_client->distroSync(toDistroSync);
    }

    for (const auto &pkg : packages) {
        switch (pkg.todo) {
        // Use the package NAME (not the full NEVRA) for upgrade / downgrade /
        // reinstall, matching how Nobara's dnf-app-center calls
        // goal.add_upgrade(name) / add_downgrade(name) / add_reinstall(name).
        //
        // Why name and not NEVRA: dnf5's add_up_down_distrosync_to_goal
        // resolves the spec and then requires an *installed* package with the
        // same name AND arch (relevant_installed_na.filter_name_arch). The
        // update list we feed in here comes from filter_upgrades(), which
        // returns the *available* candidate. When a package transitions arch
        // between releases (e.g. installed foo.noarch → available foo.x86_64,
        // or a multilib secondary arch), the available candidate's NEVRA has
        // a different arch than the installed package, so filter_name_arch
        // finds nothing. For UPGRADE dnf5 forces skip_unavailable=true, so the
        // spec is silently dropped with result=NO_PROBLEM — the transaction
        // ends up empty, resultCode stays 0, and the "Transaction Summary"
        // dialog opens with no rows (the "occasional empty summary" bug).
        //
        // Passing just the name lets resolve_pkg_spec match every arch of the
        // package, so relevant_installed_na finds the installed counterpart
        // regardless of arch differences, and the solver picks the correct
        // upgrade/downgrade/reinstall candidate internally. This is exactly
        // what `dnf upgrade <name>` does on the command line and what
        // dnf-app-center relies on.
        //
        // Install keeps the full NEVRA: add_install resolves the spec against
        // available packages only (no installed-counterpart arch check), so a
        // precise NEVRA installs exactly the package the user selected instead
        // of every arch sharing the name. remove / distro_sync already use the
        // name (remove operates on installed packages by name; distro_sync
        // intentionally syncs every arch).
        case PackageTodo::Install:    toInstall.append(pkg.nevra()); break;
        case PackageTodo::Update:     toUpdate.append(pkg.name); break;
        case PackageTodo::Remove:     toRemove.append(pkg.name); break;
        case PackageTodo::Downgrade:  toDowngrade.append(pkg.name); break;
        case PackageTodo::Reinstall:  toReinstall.append(pkg.name); break;
        case PackageTodo::DistroSync: toDistroSync.append(pkg.name); break;
        case PackageTodo::None:       break;
        }
    }

    bool ok = true;
    if (!toInstall.isEmpty())
        ok = m_client->install(toInstall) && ok;
    if (!toUpdate.isEmpty())
        ok = m_client->upgrade(toUpdate) && ok;
    if (!toRemove.isEmpty())
        ok = m_client->remove(toRemove) && ok;
    if (!toDowngrade.isEmpty())
        ok = m_client->downgrade(toDowngrade) && ok;
    if (!toReinstall.isEmpty())
        ok = m_client->reinstall(toReinstall) && ok;
    if (!toDistroSync.isEmpty())
        ok = m_client->distroSync(toDistroSync) && ok;

    return ok;
}

TransactionResult TransactionManager::buildResult(const QVariantList &transactionItems, uint resultCode)
{
    TransactionResult result;
    result.requiresOffline = transactionRequiresOffline(transactionItems);

    if (resultCode == 0 || resultCode == 1) {
        result.completed = true;
    } else {
        result.completed = false;
        result.error = i18n("Transaction resolving failed");
    }

    if (resultCode == 1) {
        result.problems = m_client->getTransactionProblemsString();
    }

    // Parse transaction items into action-based groups
    static const QHash<QString, QString> actionMap = {
        {QStringLiteral("Install"),    QStringLiteral("install")},
        {QStringLiteral("Upgrade"),    QStringLiteral("upgrade")},
        {QStringLiteral("Downgrade"),  QStringLiteral("downgrade")},
        {QStringLiteral("Reinstall"),  QStringLiteral("reinstall")},
        {QStringLiteral("Remove"),     QStringLiteral("remove")},
        {QStringLiteral("Replaced"),   QStringLiteral("replaced")},
        {QStringLiteral("Change"),     QStringLiteral("change")},
        {QStringLiteral("Obsoleted"),  QStringLiteral("obsoleted")},
        {QStringLiteral("Reason Change"), QStringLiteral("reason_change")},
    };

    // The daemon emits "Skipped" items for packages it could not include in
    // the resolved transaction. reason_skipped == "broken_dependency" means
    // the package's requires could not be satisfied (e.g. upgrading libheif
    // would break libheif-freeworld's dependency). Detect these so we can
    // block the transaction instead of letting a partial upgrade proceed.
    bool hasBrokenDepSkipped = false;

    for (const auto &item : transactionItems) {
        QVariantList parts = item.toList();
        if (parts.size() < 5)
            continue;

        QString objectType = parts[0].toString();
        if (objectType.compare(QStringLiteral("Skipped"), Qt::CaseInsensitive) == 0) {
            QVariantMap attrs = parts[3].toMap();
            if (attrs.value(QStringLiteral("reason_skipped")).toString()
                == QStringLiteral("broken_dependency")) {
                hasBrokenDepSkipped = true;
            }
            // Skipped items are not actionable — do not add them to the
            // transaction groups the dialog renders.
            continue;
        }

        QString actionStr = parts[1].toString();
        QString actionKey = actionMap.value(actionStr, actionStr.toLower());

        // parts[2] is the dnf5 "reason" string ("User", "Dependency",
        // "Weak", "Group", "External", "Dependent", ...). Anything that is
        // not "User" / "External" / empty is treated as a dependency pulled
        // in to satisfy the user's explicit requests, so the
        // TransactionResultDialog can mark it accordingly.
        QString reason = parts[2].toString();
        bool isDependency = false;
        if (!reason.isEmpty() &&
            reason != QStringLiteral("User") &&
            reason != QStringLiteral("External")) {
            isDependency = true;
        }

        QString nevra;
        QString repo;
        qint64 downloadSize = 0;
        qint64 installSize = 0;

        QVariantMap objMap = parts[4].toMap();
        nevra = objMap.value(QStringLiteral("full_nevra")).toString();
        if (nevra.isEmpty())
            nevra = objMap.value(QStringLiteral("nevra")).toString();
        repo = objMap.value(QStringLiteral("repo_id")).toString();
        // dnf5daemon returns both download_size (RPM payload, what must be
        // fetched) and install_size (on-disk footprint after install). Keep
        // both figures so the TransactionResultDialog can render two size
        // columns ("Download Size" + "Install Size") like yumex-dnf / dnf5
        // itself do. The dialog still falls back to install_size for the
        // download column when the daemon did not provide a download_size
        // (e.g. @commandline packages).
        downloadSize = objMap.value(QStringLiteral("download_size")).toLongLong();
        installSize = objMap.value(QStringLiteral("install_size")).toLongLong();
        if (downloadSize == 0)
            downloadSize = installSize;

        QVariantList entry;
        QVariantList nevraRepo;
        nevraRepo.append(nevra);
        nevraRepo.append(repo);
        entry.append(QVariant(nevraRepo));
        entry.append(QVariant(downloadSize));
        entry.append(QVariant(installSize));
        entry.append(QVariant(isDependency));

        QVariantMap &dataMap = result.data;
        QVariantList list = dataMap.value(actionKey).toList();
        list.append(QVariant(entry));
        dataMap[actionKey] = list;
    }

    // Block the transaction when the solver reported broken dependencies,
    // either as skipped broken_dependency packages (WARNING path) or as
    // resolve-log Problem entries describing unsatisfiable requires /
    // conflicts. Letting such a transaction through would apply only the
    // resolvable subset and leave dependent packages (e.g. libheif-freeworld)
    // with unsatisfied requires — a half-upgraded, broken system.
    if (result.completed && resultCode == 1 &&
        (hasBrokenDepSkipped || hasBrokenDependencyProblems(result.problems))) {
        result.completed = false;
        result.brokenDependency = true;
        result.error = i18n(
            "Dependencies not resolved. Please resolve the dependency issues "
            "and try updating again.");
    }

    return result;
}

Dnf5DaemonClient::ResolveResult TransactionManager::resolveWithLocalReinstallFallback(
    const QList<Package> &packages, const TransactionOptions &opts, bool allowErasing)
{
    auto resolveResult = m_client->resolve(allowErasing);
    if (opts.command != TransactionCommand::IsFile || !resolveResult.success)
        return resolveResult;

    // Installing a local RPM that is already installed at the same NEVRA
    // resolves successfully but produces no transaction items. Resolve that
    // exact file again as a reinstall so the confirmation dialog shows the
    // Reinstall action instead of reporting an empty / failed transaction.
    const TransactionResult installResult =
        buildResult(resolveResult.transactionItems, resolveResult.resultCode);
    if (!installResult.completed || !installResult.data.isEmpty()
        || !reportsAlreadyInstalled(installResult.problems))
        return resolveResult;

    QStringList rpmFiles;
    for (const auto &pkg : packages)
        rpmFiles.append(pkg.name);

    m_client->resetGoal();
    if (rpmFiles.isEmpty() || !m_client->reinstall(rpmFiles)) {
        const QString error = m_client->lastError();
        resolveResult.transactionItems.clear();
        resolveResult.resultCode = 2;
        resolveResult.success = false;
        resolveResult.error = error.isEmpty() ? i18n("Failed to prepare transaction") : error;
        return resolveResult;
    }
    return m_client->resolve(allowErasing);
}

TransactionResult TransactionManager::buildTransaction(const QList<Package> &packages, const TransactionOptions &opts)
{
    TransactionResult result;

    m_lastTransaction = packages;

    // No metadata refresh here.
    //
    // The update list the user is about to apply was produced by the daemon's
    // own packageList(PackageFilter::Updates) call (see Backend::fetchUpdates),
    // so the displayed packages and the daemon's on-disk metadata cache are
    // guaranteed to describe the same world. buildTransactions() calls
    // resetSession() to drop the in-memory sack, and resolve()'s fill_sack()
    // rebuilds it from that same on-disk cache — so the resolved transaction
    // always matches the queued packages. Forcing a cleanCache("expire-cache")
    // + readAllRepos() re-download here would only stall the UI for many
    // seconds without changing the result, because the cache already matches
    // what we are about to resolve.
    //
    // A full software-source refresh is reserved for startup when the daemon
    // was initially stopped, and the explicit Refresh / Refresh Metadata
    // actions. Transactions always resolve from the existing daemon cache.

    const int genBefore = m_client->reconnectCount();
    const bool buildOk = buildTransactions(packages, opts);
    // A reconnect at any point during goal setup invalidates the specs added
    // to the old session (reconnect() opens a brand-new, goal-less session).
    // Even when buildTransactions reports success, a mid-way reconnect leaves
    // the goal incomplete; resolve() would then return a misleading empty
    // transaction ("0 B / empty summary"). Detect both failure and a
    // generation bump and bail out with a retry-friendly message.
    if (!buildOk || m_client->reconnectCount() != genBefore) {
        result.error = transactionBuildError(genBefore);
        return result;
    }

    bool allowErasing = false;
    if (opts.command == TransactionCommand::SystemUpgrade ||
        opts.command == TransactionCommand::SystemDistroSync ||
        opts.command == TransactionCommand::IsFile)
        allowErasing = true;

    // Check if any package is being removed or downgraded
    for (const auto &pkg : packages) {
        if (pkg.todo == PackageTodo::Remove || pkg.todo == PackageTodo::Downgrade)
            allowErasing = true;
    }

    auto resolveResult = resolveWithLocalReinstallFallback(packages, opts, allowErasing);
    if (!resolveResult.success) {
        result.problems = m_client->getTransactionProblemsString();
        if (hasBrokenDependencyProblems(result.problems)) {
            result.brokenDependency = true;
            result.error = i18n(
                "Dependencies not resolved. Please resolve the dependency issues "
                "and try updating again.");
        } else {
            result.error = resolveResult.error;
        }
        return result;
    }

    result = buildResult(resolveResult.transactionItems, resolveResult.resultCode);

    // Defensive guard: if the goal resolved successfully (resultCode 0/1) but
    // produced no transaction items, every spec was silently dropped by dnf5
    // (e.g. an arch-transition upgrade where the available candidate's arch
    // differs from the installed one). Without this guard the caller shows a
    // blank "Transaction Summary" dialog with no rows and an enabled Apply
    // button that does nothing. Surface a clear message instead.
    if (result.completed && result.data.isEmpty()) {
        result.completed = false;
        result.error = i18n(
            "The transaction resolved to no changes. The requested packages "
            "may already be up to date or could not be matched against "
            "installed packages.");
    }

    return result;
}

TransactionResult TransactionManager::runTransaction(const TransactionOptions &opts)
{
    TransactionResult result;

    const int genBefore = m_client->reconnectCount();
    const bool buildOk = buildTransactions(m_lastTransaction, opts);
    // See buildTransaction() for why a mid-goal reconnect (even when
    // buildTransactions succeeds) must abort instead of resolving an empty
    // goal on the freshly opened session.
    if (!buildOk || m_client->reconnectCount() != genBefore) {
        result.error = transactionBuildError(genBefore);
        return result;
    }

    bool allowErasing = false;
    if (opts.command == TransactionCommand::SystemUpgrade ||
        opts.command == TransactionCommand::SystemDistroSync ||
        opts.command == TransactionCommand::IsFile)
        allowErasing = true;
    for (const auto &pkg : m_lastTransaction) {
        if (pkg.todo == PackageTodo::Remove || pkg.todo == PackageTodo::Downgrade)
            allowErasing = true;
    }

    auto resolveResult = resolveWithLocalReinstallFallback(m_lastTransaction, opts, allowErasing);
    if (!resolveResult.success) {
        result.problems = m_client->getTransactionProblemsString();
        if (hasBrokenDependencyProblems(result.problems)) {
            result.brokenDependency = true;
            result.error = i18n(
                "Dependencies not resolved. Please resolve the dependency issues "
                "and try updating again.");
        } else {
            result.error = resolveResult.error;
        }
        return result;
    }

    // Updating dnf5daemon-server restarts the daemon from its RPM scriptlet.
    // Run that transaction offline so the restart cannot kill the very process
    // applying the update. Detect it again after the final resolve so callers
    // cannot accidentally bypass the requirement through the UI option.
    result.requiresOffline = transactionRequiresOffline(resolveResult.transactionItems);
    QVariantMap transOptions;
    if (opts.offline || result.requiresOffline)
        transOptions[QStringLiteral("offline")] = true;

    // runTransaction() runs on a worker thread (QtConcurrent::run), but the
    // D-Bus progress signals emitted during do_transaction are dispatched to
    // the thread that owns Dnf5DaemonClient — the GUI/main thread. Marshal
    // the call there: doTransaction() waits on QDBusPendingCallWatcher with a
    // nested QEventLoop (the Qt counterpart of yumex-ng's async call + GLib
    // MainLoop), so every download / transaction / GPG signal reaches the UI
    // while this worker waits for the final result.
    bool transactionOk = false;
    QMetaObject::invokeMethod(m_client, [this, &transOptions, &transactionOk]() {
        transactionOk = m_client->doTransaction(transOptions);
    }, Qt::BlockingQueuedConnection);

    if (transactionOk) {
        result.completed = true;
        // The transaction just ran (install / upgrade / downgrade / reinstall
        // / remove). Restart the dnf5daemon-server service unit and promptly
        // re-acquire the D-Bus connection:
        //
        //  - The restart gives the daemon a clean in-memory state (rpmdb,
        //    repo sack, goal) instead of leaving it to serve queries from a
        //    sack that no longer matches the packages on disk. It runs via
        //    `systemctl restart dnf5daemon-server` without a polkit
        //    authentication dialog (shipped polkit rules file
        //    data/50-miryu-dnf5daemon.rules grants restarting only this
        //    unit).
        //  - The daemon process is replaced by the restart, so the session
        //    path we hold is now invalid: every subsequent D-Bus query
        //    (onRefresh -> resetSession / packageList / repoList) would hit
        //    "Not connected to D-Bus server" and recover one by one via
        //    callSync()'s retry loop, and a signal arriving on the dead
        //    session could even crash the app. restartDaemonServer()
        //    reconnects promptly and silently, once, so the caller's
        //    post-transaction queries run against a valid session.
        //    Best-effort: on failure it stays silent and the per-call
        //    recovery still kicks in as a fallback.
        m_client->restartDaemonServer();
    } else {
        result.completed = false;
        // Surface the real daemon error (e.g. polkit "Not authorized")
        // instead of a generic message, so the UI can detect auth
        // cancellation and show a friendly single dialog.
        result.error = m_client->lastError().isEmpty()
            ? i18n("Transaction execution failed")
            : m_client->lastError();
    }

    // resetGoal() clears the goal on the (possibly new) session; on a
    // freshly reopened session the goal is empty so this is a harmless
    // no-op. On a session that survived the transaction it clears the
    // consumed goal as before.
    m_client->resetGoal();
    return result;
}

TransactionResult TransactionManager::depsolve(const QList<Package> &packages)
{
    TransactionResult result;

    const int genBefore = m_client->reconnectCount();
    const bool buildOk = buildTransactions(packages, {});
    // See buildTransaction() for why a mid-goal reconnect (even when
    // buildTransactions succeeds) must abort instead of resolving an empty
    // goal on the freshly opened session.
    if (!buildOk || m_client->reconnectCount() != genBefore) {
        result.error = transactionBuildError(genBefore);
        return result;
    }

    auto resolveResult = m_client->resolve(false);
    if (!resolveResult.success) {
        result.problems = m_client->getTransactionProblemsString();
        if (hasBrokenDependencyProblems(result.problems)) {
            result.brokenDependency = true;
            result.error = i18n(
                "Dependencies not resolved. Please resolve the dependency issues "
                "and try updating again.");
        } else {
            result.error = resolveResult.error;
        }
        return result;
    }

    result = buildResult(resolveResult.transactionItems, resolveResult.resultCode);
    result.completed = resolveResult.success;
    if (result.completed && result.data.isEmpty()) {
        result.completed = false;
        result.error = i18n(
            "The transaction resolved to no changes. The requested packages "
            "may already be up to date or could not be matched against "
            "installed packages.");
    }
    m_client->resetGoal();
    return result;
}

QString TransactionManager::transactionBuildError(int reconnectCountBefore) const
{
    // If the client re-connected while the goal was being set up, the specs
    // added to the OLD session were lost — retrying resolve on the new
    // (goal-less) session would yield an incomplete transaction. Ask the user
    // to retry the whole operation instead.
    if (m_client->reconnectCount() != reconnectCountBefore) {
        return i18n("The connection to dnf5daemon-server was interrupted "
                    "while preparing the transaction. Please try again.");
    }
    return i18n("Failed to prepare transaction");
}

}
