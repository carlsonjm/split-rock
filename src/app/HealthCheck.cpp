// SPDX-License-Identifier: GPL-2.0-or-later
#include "app/HealthCheck.h"

#include "app/Battery.h"
#include "app/Product.h"
#include "app/RestorePoints.h"
#include "core/Notice.h"

#include <QDebug>
#include <cmath>
#include <QProcess>
#include <QStandardPaths>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QFile>
#include <QSettings>
#include <QSysInfo>
#include <QVariantMap>

#include <algorithm>

namespace splitrock {

namespace {

// Run as the person: nothing here changes anything.
const QString LookScript = QStringLiteral(R"SH(export LANG=C LC_ALL=C
echo "@@ failed"
# Each unit with its description: unit|description.
systemctl --failed --no-legend --plain 2>/dev/null | awk '{u = $1; $1 = $2 = $3 = $4 = ""; sub(/^ +/, ""); print u "|" $0}'
systemctl --user --failed --no-legend --plain 2>/dev/null | awk '{u = $1; $1 = $2 = $3 = $4 = ""; sub(/^ +/, ""); print u "|" $0}'
echo "@@ launchers"
# Each launcher, to name apps by what a person sees, between tabs:
# id, hidden, Name, StartupWMClass, TryExec, Exec. Apps first, so a person's
# own copy of a launcher wins; autostart entries count as hidden.
{
for d in "${XDG_DATA_HOME:-$HOME/.local/share}" $(printf '%s' "${XDG_DATA_DIRS:-/usr/local/share:/usr/share}" | tr ':' ' '); do
    for f in "$d"/applications/*.desktop; do [ -f "$f" ] && printf '%s\n' "$f"; done
done
for f in "${XDG_CONFIG_HOME:-$HOME/.config}"/autostart/*.desktop /etc/xdg/autostart/*.desktop; do
    [ -f "$f" ] && printf '%s\n' "$f"
done
} | xargs -r -d '\n' awk -F= '
    function flush() { if (id != "" && name != "") printf "%s\t%d\t%s\t%s\t%s\t%s\n", id, hidden, name, wm, te, ex; id = "" }
    FNR == 1 { flush(); id = FILENAME; sub(/.*\//, "", id); sub(/\.desktop$/, "", id)
               name = wm = te = ex = ""; hidden = (FILENAME ~ /\/autostart\//); entry = 0 }
    /^\[/ { entry = ($0 == "[Desktop Entry]"); next }
    !entry { next }
    $1 == "Name" && name == "" { name = substr($0, 6) }
    $1 == "StartupWMClass" { wm = substr($0, 16) }
    $1 == "TryExec" { te = substr($0, 9) }
    $1 == "Exec" && ex == "" { ex = substr($0, 6) }
    ($1 == "NoDisplay" || $1 == "Hidden") && $2 == "true" { hidden = 1 }
    $1 == "Type" && $2 != "Application" { hidden = 1 }
    END { flush() }' 2>/dev/null
echo "@@ disk"
df -Pk / 2>/dev/null | awk 'NR==2 {print $2, $4}'
echo "@@ drive"
command -v udisksctl >/dev/null 2>&1 && udisksctl dump 2>/dev/null \
    | grep -E '^[[:space:]]*(SmartFailing|SmartCriticalWarning|SmartPercentUsed):'
echo "@@ lastupdate"
grep -a "starting full system upgrade" /var/log/pacman.log 2>/dev/null | tail -n 1
echo "@@ snapper"
command -v snapper >/dev/null 2>&1 && [ -f /etc/snapper/configs/root ] && echo yes
echo "@@ points"
command -v snapper >/dev/null 2>&1 && snapper -c root --jsonout list 2>/dev/null
echo "@@ pacnew"
find /etc -name '*.pacnew' 2>/dev/null
echo "@@ crashes"
command -v coredumpctl >/dev/null 2>&1 && coredumpctl list --since "7 days ago" --json=short --no-pager 2>/dev/null
echo "@@ pkgcache"
du -sk /var/cache/pacman/pkg 2>/dev/null | cut -f1
echo "@@ kernel"
uname -r
# Missing only counts where kernels are installed as packages at all.
if [ -d "/usr/lib/modules/$(uname -r)" ] || [ -z "$(ls -A /usr/lib/modules 2>/dev/null)" ]; then echo present; else echo missing; fi
echo "@@ packages"
command -v pacman >/dev/null 2>&1 && pacman -Dk 2>&1 | grep '^error' | head -n 20
echo "@@ lock"
[ -e /var/lib/pacman/db.lck ] && ! pgrep -x 'pacman|paru|yay|pamac|pamac-daemon|packagekitd' >/dev/null 2>&1 && echo stuck
echo "@@ downloads"
d=$(xdg-user-dir DOWNLOAD 2>/dev/null)
{ [ -z "$d" ] || [ "$d" = "$HOME" ]; } && d="$HOME/Downloads"
[ -d "$d" ] && find "$d" -mindepth 1 -maxdepth 1 -type f -ctime +90 -atime +90 -printf '%s\n' 2>/dev/null
echo "@@ end"
)SH");

QDateTime logTime(const QString &line)
{
    static const QRegularExpression stamp(QStringLiteral(R"(^\[(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)([+-]\d\d)(\d\d)\])"));
    const QRegularExpressionMatch m = stamp.match(line);
    if (!m.hasMatch())
        return {};
    return QDateTime::fromString(m.captured(1) + m.captured(2) + QLatin1Char(':') + m.captured(3), Qt::ISODate);
}

QString days(qint64 n)
{
    if (n <= 0)
        return QStringLiteral("today");
    if (n == 1)
        return QStringLiteral("yesterday");
    return QStringLiteral("%1 days ago").arg(n);
}

// Where the last look's time and findings are kept: the only things the check
// writes.
const QString Organization = QStringLiteral("split-rock");
const QString Settings = QStringLiteral("upkeep");

// A launcher from the look's "launchers" lines: what a person sees an app
// called, and what ties a process or a service to it.
struct Launcher {
    QString id;
    bool hidden = false;
    QString name;
    QString wmClass;
    QString tryExec;
    QString exec;
};

QList<Launcher> readLaunchers(const QStringList &lines)
{
    QList<Launcher> launchers;
    QSet<QString> seen;
    for (const QString &line : lines) {
        const QStringList parts = line.split(QLatin1Char('\t'));
        if (parts.size() < 3 || parts.at(0).isEmpty() || parts.at(2).trimmed().isEmpty())
            continue;
        // The first launcher with an id is the one in use: a person's own
        // copy comes before the system's.
        if (seen.contains(parts.at(0)))
            continue;
        seen.insert(parts.at(0));
        launchers.append({parts.at(0), parts.at(1) == QLatin1String("1"), parts.at(2).trimmed(),
                          parts.value(3).trimmed(), parts.value(4).trimmed(), parts.mid(5).join(QLatin1Char('\t')).trimmed()});
    }
    return launchers;
}

// The program a launcher runs: Exec's first word that is not env or a
// setting, without its folder or the quotes around a path.
QString program(const QString &exec)
{
    const QString line = exec.trimmed();
    QStringList words;
    for (qsizetype at = 0; at < line.size();) {
        if (line.at(at) == QLatin1Char(' ')) {
            ++at;
            continue;
        }
        const bool quoted = line.at(at) == QLatin1Char('"');
        const qsizetype start = quoted ? at + 1 : at;
        qsizetype end = line.indexOf(quoted ? QLatin1Char('"') : QLatin1Char(' '), start);
        if (end < 0)
            end = line.size();
        words.append(line.mid(start, end - start));
        at = end + 1;
    }
    for (const QString &word : std::as_const(words)) {
        if (word == QLatin1String("env") || word.contains(QLatin1Char('=')))
            continue;
        return word.section(QLatin1Char('/'), -1);
    }
    return {};
}

// systemd's escape for a unit name: \x2d back to "-".
QString unescaped(const QString &name)
{
    static const QRegularExpression escape(QStringLiteral(R"(\\x([0-9a-fA-F]{2}))"));
    QString out;
    qsizetype at = 0;
    for (auto it = escape.globalMatch(name); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        out += name.mid(at, m.capturedStart() - at) + QChar(m.captured(1).toInt(nullptr, 16));
        at = m.capturedEnd();
    }
    return out + name.mid(at);
}

// A failed unit as a person reads it. An app's own unit
// (app-<launcher>@<instance>.service, app-<launcher>-<instance>.scope, either
// maybe with the launching program's name first) is named by its launcher;
// any other by its description; only with neither, its name without ".service".
QString serviceName(const QString &unit, const QString &description, const QList<Launcher> &launchers)
{
    static const QRegularExpression appUnit(QStringLiteral(R"(^app-(.+?)(?:@[^@]*)?\.(?:service|scope)$)"));
    if (const QRegularExpressionMatch m = appUnit.match(unit); m.hasMatch()) {
        // Still escaped, a "-" only ever separates: the launching program's
        // name before the launcher, an instance after it.
        QStringList candidates;
        QString body = m.captured(1);
        for (int i = 0; i < 4 && !body.isEmpty(); ++i) {
            candidates.append(unescaped(body));
            if (!body.contains(QLatin1Char('-')))
                break;
            candidates.append(unescaped(body.section(QLatin1Char('-'), 1)));
            body = body.section(QLatin1Char('-'), 0, -2);
        }
        for (const QString &candidate : std::as_const(candidates)) {
            for (const Launcher &launcher : launchers) {
                if (launcher.id.compare(candidate, Qt::CaseInsensitive) == 0)
                    return launcher.name;
            }
        }
    }
    if (!description.trimmed().isEmpty())
        return description.trimmed();
    QString name = unit;
    for (const QLatin1String suffix : {QLatin1String(".service"), QLatin1String(".scope"), QLatin1String(".mount"),
                                       QLatin1String(".socket"), QLatin1String(".timer")}) {
        if (name.endsWith(suffix))
            return name.chopped(suffix.size());
    }
    return name;
}

// The desktop's own programs, which have no launcher a person opens.
const QHash<QString, QString> &desktopParts()
{
    static const QHash<QString, QString> parts{
        {QStringLiteral("plasmashell"), QStringLiteral("the desktop")},
        {QStringLiteral("kwin_wayland"), QStringLiteral("the window manager")},
        {QStringLiteral("kwin_x11"), QStringLiteral("the window manager")},
        {QStringLiteral("ksecretd"), QStringLiteral("the password keeper")},
        {QStringLiteral("kwalletd6"), QStringLiteral("the password keeper")},
        {QStringLiteral("kded6"), QStringLiteral("the desktop's background helper")},
        {QStringLiteral("xdg-desktop-portal-kde"), QStringLiteral("the desktop's file picker")},
    };
    return parts;
}

// A crashed program as a person reads it: the desktop's own part by what it
// is, an app by its launcher's name, found by the program it runs, then by
// its id (org.onlyoffice.desktopeditors for DesktopEditors), then by
// StartupWMClass, then by a variant of the program's name. Only one launcher
// at a step counts; with none, the program's name is written as words.
QString crashName(const QString &exe, const QList<Launcher> &launchers)
{
    if (const auto part = desktopParts().constFind(exe); part != desktopParts().constEnd())
        return *part;
    const auto only = [&launchers](const auto &matches) -> QString {
        QString found;
        for (const Launcher &launcher : launchers) {
            if (launcher.hidden || !matches(launcher))
                continue;
            if (!found.isEmpty() && found != launcher.name)
                return QStringLiteral("\n"); // more than one
            found = launcher.name;
        }
        return found;
    };
    const auto same = [&exe](const QString &word) { return !word.isEmpty() && word.compare(exe, Qt::CaseInsensitive) == 0; };
    const auto variant = [&exe](const QString &word) {
        return word.size() > exe.size() + 1 && word.startsWith(exe, Qt::CaseInsensitive)
            && QStringLiteral("-_.").contains(word.at(exe.size()));
    };
    for (const QString &found : {only([&](const Launcher &l) { return same(program(l.exec)) || same(program(l.tryExec)); }),
                                 only([&](const Launcher &l) {
                                     return same(l.id) || l.id.endsWith(QLatin1Char('.') + exe, Qt::CaseInsensitive);
                                 }),
                                 only([&](const Launcher &l) { return same(l.wmClass); }),
                                 // A variant of the same program, as
                                 // output-browser-gecko is of output-browser.
                                 only([&](const Launcher &l) {
                                     return variant(program(l.exec)) || variant(l.id.section(QLatin1Char('.'), -1))
                                         || variant(l.wmClass);
                                 })}) {
        if (found == QLatin1String("\n"))
            break;
        if (!found.isEmpty())
            return found;
    }
    // With no launcher, the program's name as words: output-browser reads
    // "Output browser"; one with capitals of its own keeps them.
    QString words = exe;
    words.replace(QLatin1Char('-'), QLatin1Char(' ')).replace(QLatin1Char('_'), QLatin1Char(' '));
    words = words.simplified();
    if (words.isEmpty())
        return exe;
    if (words == words.toLower())
        words[0] = words.at(0).toUpper();
    return words;
}

// The question about this week's crashes, with what Split Rock knows of each
// app, so the answer is about these apps rather than crashes in general.
struct Crashed {
    QString name; ///< As a person reads it.
    QString exe;  ///< The program, for what Split Rock knows of it.
    int count = 0;
};

QString crashQuestion(const QList<Crashed> &apps, int total, int together)
{
    static const QHash<QString, QString> known{
        {QStringLiteral("xdg-desktop-portal-kde"),
         QStringLiteral("the part of the desktop that opens file pickers, screenshots and screen sharing for apps; "
                        "it often crashes as the desktop shuts down at a sign-out or restart, or after a desktop "
                        "update until the next restart")},
        {QStringLiteral("kscreen-doctor"),
         QStringLiteral("a small tool that other programs run to change screen settings such as the refresh rate or "
                        "resolution; nobody opens it by hand, so a program on this computer runs it, such as a "
                        "power or display tool, and that program is the one to look at")},
        {QStringLiteral("ksecretd"),
         QStringLiteral("the desktop's password keeper (KWallet), which apps ask for saved passwords; it can crash "
                        "as the desktop shuts down or while the wallet is locked")},
        {QStringLiteral("kwin_wayland"),
         QStringLiteral("the part that draws every window; when it crashes, windows flash or the session restarts")},
        {QStringLiteral("plasmashell"),
         QStringLiteral("the desktop itself: the panel, the wallpaper and its widgets")},
        {QStringLiteral("kded6"), QStringLiteral("the desktop's background helper for many small services")},
    };
    QStringList names;
    QStringList about;
    for (qsizetype i = 0; i < std::min<qsizetype>(3, apps.size()); ++i) {
        const Crashed &app = apps.at(i);
        const QString name = app.name == app.exe ? app.name : QStringLiteral("%1 (%2)").arg(app.name, app.exe);
        names.append(app.count > 1 ? QStringLiteral("%1 (%2 times)").arg(name).arg(app.count) : name);
        if (known.contains(app.exe))
            about.append(QStringLiteral("%1 is %2.").arg(app.exe, known.value(app.exe)));
    }
    QString question = QStringLiteral("These apps crashed on my computer this week: %1.").arg(names.join(QStringLiteral(", ")));
    if (!about.isEmpty())
        question += QLatin1Char(' ') + about.join(QLatin1Char(' '));
    if (total > 1 && together * 2 >= total)
        question += QStringLiteral(" Most of the crashes happened at the same moments as each other, which points "
                                   "to one cause, such as signing out or restarting, rather than each app failing on "
                                   "its own.");
    else if (total > 1)
        question += QStringLiteral(" They happened at different times, each on its own.");
    question += QStringLiteral(" For each app, say in a sentence what it is and the likely reason here, then what I "
                               "can do.");
    return question;
}

} // namespace

QVariantMap HealthCheck::Item::toMap() const
{
    return {{QStringLiteral("id"), id},
            {QStringLiteral("title"), title},
            {QStringLiteral("state"), state},
            {QStringLiteral("detail"), detail},
            {QStringLiteral("action"), action},
            {QStringLiteral("actionLabel"), actionLabel},
            {QStringLiteral("question"), question}};
}

HealthCheck::Item HealthCheck::Item::fromMap(const QVariantMap &map)
{
    return {map.value(QStringLiteral("id")).toString(),        map.value(QStringLiteral("title")).toString(),
            map.value(QStringLiteral("state")).toString(),     map.value(QStringLiteral("detail")).toString(),
            map.value(QStringLiteral("action")).toString(),    map.value(QStringLiteral("actionLabel")).toString(),
            map.value(QStringLiteral("question")).toString()};
}

QString HealthCheck::tile(const Item &item)
{
    if (item.state == QLatin1String("good"))
        return {};
    // The detail's words without its full stop.
    QString detail = item.detail;
    if (detail.endsWith(QLatin1Char('.')))
        detail.chop(1);
    if (item.id == QLatin1String("services")) {
        const int n = detail.startsWith(QLatin1String("One ")) ? 1 : detail.section(QLatin1Char(' '), 0, 0).toInt();
        return n > 1 ? QStringLiteral("%1 background services didn't start").arg(n)
                     : QStringLiteral("A background service didn't start");
    }
    if (item.id == QLatin1String("space"))
        return QStringLiteral("Only %1 free on the disk").arg(detail.section(QStringLiteral(" free"), 0, 0));
    if (item.id == QLatin1String("drive"))
        return item.state == QLatin1String("bad") ? QStringLiteral("The drive reports a problem")
                                                  : QStringLiteral("The drive is wearing out");
    if (item.id == QLatin1String("battery"))
        return item.question.contains(QLatin1String("fault")) ? QStringLiteral("The battery reports a fault")
                                                               : QStringLiteral("The battery has worn down");
    if (item.id == QLatin1String("updates"))
        return detail;
    if (item.id == QLatin1String("restore"))
        return item.action == QLatin1String("ask") ? QStringLiteral("No restore points are being taken")
                                                   : QStringLiteral("The newest restore point is old");
    if (item.id == QLatin1String("settings"))
        return QStringLiteral("New settings files wait beside yours");
    if (item.id == QLatin1String("crashes"))
        return QStringLiteral("%1 crashes this week").arg(detail.section(QLatin1Char(' '), 0, 0));
    if (item.id == QLatin1String("restart"))
        return QStringLiteral("Restart to finish the update");
    if (item.id == QLatin1String("packages"))
        return item.title == QLatin1String("Installing") ? QStringLiteral("An update was cut off")
                                                         : QStringLiteral("The installed apps list has a problem");
    if (item.id == QLatin1String("downloads"))
        return QStringLiteral("Old downloads take %1").arg(detail.section(QStringLiteral(" take "), 1));
    if (item.id == QLatin1String("pkgcache"))
        return QStringLiteral("Old update copies take %1").arg(detail.section(QStringLiteral("take "), 1));
    return item.title;
}

HealthCheck::HealthCheck(QObject *parent)
    : Chore(parent)
    , m_checked(QSettings(Organization, Settings).value(QStringLiteral("health/checked")).toDateTime())
    , m_lastAttention(QSettings(Organization, Settings).value(QStringLiteral("health/attention"), -1).toInt())
    , m_lookScript(LookScript)
    , m_coreSettings(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + QStringLiteral("/split-rock-corerc"))
{
    for (const QVariant &item : QSettings(Organization, Settings).value(QStringLiteral("health/items")).toList())
        m_items.append(Item::fromMap(item.toMap()));
}

bool HealthCheck::busy() const
{
    return stage() == QLatin1String("looking");
}

std::optional<HealthCheck::Item> HealthCheck::batteryItem(const BatteryReading &battery)
{
    const int health = battery.health();
    if (health < 0 && battery.fault.isEmpty())
        return std::nullopt;
    const QString charges = battery.cycles > 0 ? QStringLiteral(", after %1 charges").arg(battery.cycles) : QString();
    Item item{QStringLiteral("battery"), QStringLiteral("Battery"), QStringLiteral("good"), {}, {}, {}, {}};
    if (!battery.fault.isEmpty()) {
        item.state = QStringLiteral("bad");
        item.detail = QStringLiteral("It reports a fault: %1. Keep an eye on it while it charges.").arg(battery.fault.toLower());
        item.question = QStringLiteral("My computer's battery reports a fault (\"%1\")%2. What does it mean, is it safe to "
                                       "keep using and charging, and should it be replaced?")
                            .arg(battery.fault, health >= 0 ? QStringLiteral("; it holds %1% of its original charge").arg(health)
                                                            : QString());
    } else if (health < BatteryWornBelow) {
        item.state = QStringLiteral("bad");
        item.detail = QStringLiteral("Holds %1% of its original charge. It runs out sooner than it did new.").arg(health);
        item.question = QStringLiteral("My computer's battery now holds only %1% of its original charge%2. Is that "
                                       "normal wear, can I make it last longer, and is it time to replace it?")
                            .arg(health).arg(charges);
    } else {
        item.detail = QStringLiteral("Holds %1% of its original charge.").arg(health);
        return item;
    }
    item.action = QStringLiteral("ask");
    item.actionLabel = QStringLiteral("Copy for help");
    return item;
}

QString HealthCheck::batteryLook()
{
    return batterySection(readBatteries(QStringLiteral("/sys/class/power_supply"), QDBusConnection::systemBus()));
}

QList<HealthCheck::Item> HealthCheck::readLook(const QString &output, const QDateTime &now, int notice)
{
    const QMap<QString, QStringList> found = sections(output);
    const QList<Launcher> launchers = readLaunchers(found.value(QStringLiteral("launchers")));
    QList<Item> items;

    // Services, by the names a person knows them by; the question keeps
    // each unit's own name for whoever answers it.
    {
        QStringList failed;
        QStringList named;
        QStringList asked;
        for (const QString &line : found.value(QStringLiteral("failed"))) {
            const QString unit = line.section(QLatin1Char('|'), 0, 0).trimmed();
            if (unit.isEmpty() || failed.contains(unit))
                continue;
            failed.append(unit);
            const QString name = serviceName(unit, line.section(QLatin1Char('|'), 1), launchers);
            if (!named.contains(name))
                named.append(name);
            asked.append(name == unit ? unit : QStringLiteral("%1 (%2)").arg(name, unit));
        }
        if (failed.isEmpty()) {
            items.append({QStringLiteral("services"), QStringLiteral("Services"), QStringLiteral("good"),
                          QStringLiteral("Everything that runs in the background started."), {}, {}, {}});
        } else {
            const QString names = named.mid(0, 3).join(QStringLiteral(", ")) + (named.size() > 3 ? QStringLiteral("…") : QString());
            items.append({QStringLiteral("services"), QStringLiteral("Services"), QStringLiteral("bad"),
                          failed.size() == 1 ? QStringLiteral("One didn't start: %1.").arg(names)
                                             : QStringLiteral("%1 didn't start: %2.").arg(failed.size()).arg(names),
                          QStringLiteral("ask"), QStringLiteral("Ask about it"),
                          QStringLiteral("These background services failed to start on my computer: %1. What do they do, "
                                         "and does it matter?").arg(asked.join(QStringLiteral(", ")))});
        }
    }

    // Space.
    {
        const QStringList disk = found.value(QStringLiteral("disk")).value(0).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (disk.size() == 2 && disk.at(0).toLongLong() > 0) {
            const qint64 total = disk.at(0).toLongLong();
            const qint64 free = disk.at(1).toLongLong();
            // Full as Core counts it, whole percent rounded down, so the row
            // turns worth a look at the same point Core first says so. A
            // drive all but full is a problem whatever the setting.
            const int full = int(std::floor(100.0 * double(total - free) / double(total)));
            const QString words = QStringLiteral("%1 free of %2.").arg(size(free), size(total));
            const QString state = full >= 95 || free < 2 * 1024 * 1024    ? QStringLiteral("bad")
                                : full >= core::storageTickerAt(notice) ? QStringLiteral("warn")
                                                                        : QStringLiteral("good");
            items.append({QStringLiteral("space"), QStringLiteral("Space"), state, words,
                          state == QLatin1String("good") ? QString() : QStringLiteral("space"),
                          state == QLatin1String("good") ? QString() : QStringLiteral("Free up space"), {}});
        }
    }

    // The drive's own report, where it gives one.
    {
        bool failing = false;
        bool warning = false;
        int worn = -1;
        for (const QString &line : found.value(QStringLiteral("drive"))) {
            const QString value = line.section(QLatin1Char(':'), 1).trimmed();
            if (line.startsWith(QLatin1String("SmartFailing")))
                failing = failing || value == QLatin1String("true");
            else if (line.startsWith(QLatin1String("SmartCriticalWarning")))
                warning = warning || (!value.isEmpty() && value != QLatin1String("[]") && value != QLatin1String("0"));
            else if (line.startsWith(QLatin1String("SmartPercentUsed")))
                worn = std::max(worn, value.toInt());
        }
        if (failing || warning) {
            items.append({QStringLiteral("drive"), QStringLiteral("Drive"), QStringLiteral("bad"),
                          QStringLiteral("The drive reports a problem. Copy your files somewhere safe soon."),
                          QStringLiteral("ask"), QStringLiteral("Ask about it"),
                          QStringLiteral("My computer's drive reports a health problem. How do I back up my files, and "
                                         "what should I do next?")});
        } else if (!found.value(QStringLiteral("drive")).isEmpty()) {
            items.append({QStringLiteral("drive"), QStringLiteral("Drive"),
                          worn >= 90 ? QStringLiteral("warn") : QStringLiteral("good"),
                          worn >= 90 ? QStringLiteral("It reports %1% of its life used.").arg(worn)
                                     : QStringLiteral("It reports no problems."),
                          {}, {}, {}});
        }
    }

    // The battery: what it holds now, against when it was new, and any fault
    // it reports. Worn under BatteryWornBelow, or a fault, is a problem no
    // Helper fixes, so it is copied for help. No battery, no row.
    {
        const QStringList parts = found.value(QStringLiteral("battery")).value(0).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.size() >= 3) {
            BatteryReading battery;
            battery.full = parts.at(0).toLongLong();
            battery.design = parts.at(1).toLongLong();
            battery.cycles = parts.at(2).toInt();
            battery.fault = parts.mid(3).join(QLatin1Char(' '));
            if (std::optional<Item> item = batteryItem(battery))
                items.append(*item);
        }
    }

    // Updates.
    {
        const QDateTime last = logTime(found.value(QStringLiteral("lastupdate")).value(0));
        if (last.isValid()) {
            const qint64 ago = last.daysTo(now);
            const QString state = ago > 30 ? QStringLiteral("warn") : QStringLiteral("good");
            items.append({QStringLiteral("updates"), QStringLiteral("Updates"), state,
                          QStringLiteral("Last updated %1.").arg(days(ago)),
                          ago > 14 ? QStringLiteral("update") : QString(),
                          ago > 14 ? QStringLiteral("Check for updates") : QString(), {}});
        }
    }

    // Restore points.
    {
        if (!found.value(QStringLiteral("snapper")).contains(QStringLiteral("yes"))) {
            items.append({QStringLiteral("restore"), QStringLiteral("Restore points"), QStringLiteral("warn"),
                          QStringLiteral("This computer doesn't take them, so a bad update can't be gone back from."),
                          QStringLiteral("ask"), QStringLiteral("Ask about it"),
                          QStringLiteral("My computer doesn't take restore points (snapshots). Should it, and how do I "
                                         "set them up safely?")});
        } else {
            const QList<RestorePoints::Point> points
                = RestorePoints::readList(found.value(QStringLiteral("points")).join(QLatin1Char('\n')));
            if (!points.isEmpty() && points.first().date.isValid()) {
                const qint64 ago = points.first().date.daysTo(now);
                items.append({QStringLiteral("restore"), QStringLiteral("Restore points"),
                              ago > 30 ? QStringLiteral("warn") : QStringLiteral("good"),
                              QStringLiteral("%1 kept; the newest is from %2.").arg(points.size()).arg(days(ago)),
                              QStringLiteral("restore"), QStringLiteral("See them"), {}});
            } else {
                items.append({QStringLiteral("restore"), QStringLiteral("Restore points"), QStringLiteral("good"),
                              QStringLiteral("Taken before each change."), QStringLiteral("restore"),
                              QStringLiteral("See them"), {}});
            }
        }
    }

    // Settings files an update left beside the person's own.
    {
        const QStringList files = found.value(QStringLiteral("pacnew"));
        if (!files.isEmpty())
            // Usual after updates, and nothing the person can do: their own
            // files stay in use. Listed, not counted as something to look at;
            // Copy for help hands the names to whoever helps.
            items.append({QStringLiteral("settings"), QStringLiteral("Settings files"), QStringLiteral("good"),
                          (files.size() == 1 ? QStringLiteral("An update brought a newer version of 1 system settings file. ")
                                             : QStringLiteral("Updates brought newer versions of %1 system settings files. ").arg(files.size()))
                              + QStringLiteral("Yours stay in use, which is usual; it matters only if something stops working."),
                          QStringLiteral("ask"), QStringLiteral("Ask about them"),
                          QStringLiteral("Updates left new versions of these settings files beside mine: %1. Which "
                                         "ones matter, and what should I do?").arg(files.join(QStringLiteral(", ")))});
    }

    // Crashes this week, by app.
    {
        const QJsonDocument doc = QJsonDocument::fromJson(found.value(QStringLiteral("crashes")).join(QLatin1Char('\n')).toUtf8());
        QMap<QString, int> byApp;
        QHash<QString, QString> exeOf; // name -> the first program with it
        // Which apps crashed in each minute, to tell crashes that came
        // together, as at a sign-out, from ones that came alone.
        QMap<qint64, QSet<QString>> byMinute;
        QList<std::pair<qint64, QString>> each;
        int total = 0;
        for (const QJsonValue &v : doc.array()) {
            const QString binary = v.toObject().value(QStringLiteral("exe")).toString().section(QLatin1Char('/'), -1);
            if (binary.isEmpty())
                continue;
            // One app, however many programs it crashed in, counts once.
            const QString exe = crashName(binary, launchers);
            if (!exeOf.contains(exe))
                exeOf.insert(exe, binary);
            ++byApp[exe];
            ++total;
            const qint64 minute = qint64(v.toObject().value(QStringLiteral("time")).toDouble() / 60e6);
            byMinute[minute].insert(exe);
            each.append({minute, exe});
        }
        const int together = int(std::count_if(each.cbegin(), each.cend(), [&byMinute](const auto &e) {
            return byMinute.value(e.first).size() > 1;
        }));
        if (doc.isArray()) {
            if (total == 0) {
                items.append({QStringLiteral("crashes"), QStringLiteral("Crashes"), QStringLiteral("good"),
                              QStringLiteral("Nothing crashed this week."), {}, {}, {}});
            } else {
                QList<Crashed> apps;
                for (auto it = byApp.cbegin(); it != byApp.cend(); ++it)
                    apps.append({it.key(), exeOf.value(it.key()), it.value()});
                std::stable_sort(apps.begin(), apps.end(), [](const Crashed &a, const Crashed &b) { return a.count > b.count; });
                QStringList names;
                for (qsizetype i = 0; i < std::min<qsizetype>(3, apps.size()); ++i)
                    names.append(apps.at(i).count > 1 ? QStringLiteral("%1 (%2)").arg(apps.at(i).name).arg(apps.at(i).count)
                                                      : apps.at(i).name);
                items.append({QStringLiteral("crashes"), QStringLiteral("Crashes"),
                              total >= 3 ? QStringLiteral("warn") : QStringLiteral("good"),
                              total == 1 ? QStringLiteral("1 this week: %1.").arg(names.join(QStringLiteral(", ")))
                                         : QStringLiteral("%1 this week: %2.").arg(total).arg(names.join(QStringLiteral(", "))),
                              total >= 3 ? QStringLiteral("ask") : QString(),
                              total >= 3 ? QStringLiteral("Ask about it") : QString(),
                              crashQuestion(apps, total, together)});
            }
        }
    }

    // Old copies of packages, when they take a lot.
    {
        const qint64 kb = found.value(QStringLiteral("pkgcache")).value(0).toLongLong();
        if (kb > 5LL * 1024 * 1024)
            items.append({QStringLiteral("pkgcache"), QStringLiteral("Old copies"), QStringLiteral("warn"),
                          QStringLiteral("Copies of past updates take %1.").arg(size(kb)), QStringLiteral("space"),
                          QStringLiteral("Free up space"), {}});
    }

    // A new kernel installed under the one running: the last update finishes
    // when the computer starts again.
    {
        const QStringList kernel = found.value(QStringLiteral("kernel"));
        if (kernel.size() >= 2 && kernel.at(1) == QLatin1String("missing"))
            items.append({QStringLiteral("restart"), QStringLiteral("Restart"), QStringLiteral("warn"),
                          QStringLiteral("A restart finishes the last update. Until then, some devices and apps may not work."),
                          QStringLiteral("restart"), QStringLiteral("Restart"), {}});
    }

    // The package manager's own list of what is installed.
    {
        if (found.value(QStringLiteral("lock")).contains(QStringLiteral("stuck"))) {
            items.append({QStringLiteral("packages"), QStringLiteral("Installing"), QStringLiteral("bad"),
                          QStringLiteral("An update or install was cut off, so nothing else can install until it's put right."),
                          QStringLiteral("ask"), QStringLiteral("Ask about it"),
                          QStringLiteral("The package manager on my computer is locked (/var/lib/pacman/db.lck is there) "
                                         "but nothing is installing. Was an update cut off, and how do I put it right "
                                         "safely?")});
        } else if (const QStringList errors = found.value(QStringLiteral("packages")); !errors.isEmpty()) {
            items.append({QStringLiteral("packages"), QStringLiteral("Installed apps"), QStringLiteral("bad"),
                          errors.size() == 1 ? QStringLiteral("The list of what's installed has a problem.")
                                             : QStringLiteral("The list of what's installed has %1 problems.").arg(errors.size()),
                          QStringLiteral("ask"), QStringLiteral("Ask about it"),
                          QStringLiteral("Checking my computer's list of installed packages (pacman -Dk) found this:\n%1\n"
                                         "What does it mean, and how do I fix it safely?").arg(errors.join(QLatin1Char('\n')))});
        }
    }

    // Downloads that sat unopened for three months, when they take a lot. They
    // are the person's own files, so the card only opens the folder: moving
    // them to the Trash would free nothing until it is emptied, and deleting
    // them can't be undone.
    {
        int count = 0;
        qint64 bytes = 0;
        for (const QString &line : found.value(QStringLiteral("downloads"))) {
            bool ok = false;
            const qint64 b = line.toLongLong(&ok);
            if (ok) {
                bytes += b;
                ++count;
            }
        }
        if (bytes >= 1024LL * 1024 * 1024)
            items.append({QStringLiteral("downloads"), QStringLiteral("Old downloads"), QStringLiteral("warn"),
                          QStringLiteral("%1 files you downloaded over three months ago and haven't opened since take %2.")
                              .arg(count).arg(size(bytes / 1024)),
                          QStringLiteral("downloads"), QStringLiteral("Show them"), {}});
    }

    // Problems first, then what's worth a look, then what's good.
    const auto rank = [](const Item &i) {
        return i.state == QLatin1String("bad") ? 0 : i.state == QLatin1String("warn") ? 1 : 2;
    };
    std::stable_sort(items.begin(), items.end(), [&rank](const Item &a, const Item &b) { return rank(a) < rank(b); });
    return items;
}

QString HealthCheck::defaultLookScript()
{
    return LookScript;
}

bool HealthCheck::lookFinished(const QString &output)
{
    return sections(output).contains(QStringLiteral("end"));
}

QString HealthCheck::report(const QList<Item> &items)
{
    const int attention = int(std::count_if(items.cbegin(), items.cend(), [](const Item &i) { return i.state != QLatin1String("good"); }));
    QStringList lines{attention == 0 ? QStringLiteral("Health check: nothing needs a look.")
                      : attention == 1 ? QStringLiteral("Health check: 1 thing needs a look.")
                                       : QStringLiteral("Health check: %1 things need a look.").arg(attention)};
    for (const Item &item : items) {
        const QString state = item.state == QLatin1String("bad")    ? QStringLiteral("problem")
                            : item.state == QLatin1String("warn")   ? QStringLiteral("look")
                                                                    : QStringLiteral("good");
        lines.append(QStringLiteral("%1  %2: %3").arg(state.leftJustified(7), item.title, item.detail));
    }
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

QString HealthCheck::facts(const QList<Item> &items)
{
    QString out;
    for (const Item &item : items) {
        const QString state = item.state == QLatin1String("bad")    ? QStringLiteral("problem")
                            : item.state == QLatin1String("warn")   ? QStringLiteral("look")
                                                                    : QStringLiteral("good");
        // A tab or a line break inside the words would split the line.
        const auto plain = [](QString text) { return text.replace(QLatin1Char('\t'), QLatin1Char(' ')).replace(QLatin1Char('\n'), QLatin1Char(' ')); };
        out += state + QLatin1Char('\t') + plain(item.id) + QLatin1Char('\t') + plain(item.title) + QLatin1Char('\t')
            + plain(item.detail) + QLatin1Char('\n');
    }
    return out;
}

QVariantList HealthCheck::itemList() const
{
    QVariantList list;
    for (const Item &item : m_items)
        list.append(item.toMap());
    return list;
}

int HealthCheck::attention() const
{
    // Before this run's own look, what the last one found.
    if (m_items.isEmpty())
        return std::max(0, m_lastAttention);
    return int(std::count_if(m_items.cbegin(), m_items.cend(), [](const Item &i) { return i.state != QLatin1String("good"); }));
}

QString HealthCheck::lastChecked() const
{
    if (!m_checked.isValid())
        return QString();
    const qint64 ago = m_checked.daysTo(QDateTime::currentDateTime());
    return ago <= 0 ? QStringLiteral("Today") : ago == 1 ? QStringLiteral("Yesterday") : QStringLiteral("%1 days ago").arg(ago);
}

bool HealthCheck::watched() const
{
    QSettings core(m_coreSettings, QSettings::IniFormat);
    return core.value(QStringLiteral("Enabled"), true).toBool()
        && core.value(QStringLiteral("Health/Enabled"), true).toBool();
}

QString HealthCheck::helpText(const QString &question) const
{
    return helpText(question, aboutThisComputer());
}

QString HealthCheck::helpText(const QString &question, const QString &computer)
{
    if (computer.isEmpty())
        return question;
    return question + QStringLiteral("\n\nAbout my computer:\n") + computer;
}

QString HealthCheck::aboutThisComputer()
{
    const auto line = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).trimmed() : QString();
    };
    QStringList lines;
    const QString model = (line(QStringLiteral("/sys/class/dmi/id/sys_vendor")) + QLatin1Char(' ')
                           + line(QStringLiteral("/sys/class/dmi/id/product_name"))).trimmed();
    if (!model.isEmpty())
        lines.append(QStringLiteral("Computer: %1").arg(model));
    lines.append(QStringLiteral("System: %1").arg(QSysInfo::prettyProductName()));
    lines.append(QStringLiteral("Linux kernel: %1").arg(QSysInfo::kernelVersion()));
    // "plasmashell 6.8.0", where Plasma is installed.
    QProcess plasma;
    plasma.start(QStringLiteral("plasmashell"), {QStringLiteral("--version")});
    if (plasma.waitForFinished(2000) && plasma.exitStatus() == QProcess::NormalExit && plasma.exitCode() == 0) {
        const QString version = QString::fromUtf8(plasma.readAllStandardOutput()).trimmed().section(QLatin1Char(' '), -1);
        if (!version.isEmpty())
            lines.append(QStringLiteral("KDE Plasma: %1").arg(version));
    } else {
        plasma.kill();
    }
    return lines.join(QLatin1Char('\n'));
}

void HealthCheck::openDownloads()
{
    const QString folder = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (!folder.isEmpty())
        QProcess::startDetached(QStringLiteral("xdg-open"), {folder});
}

void HealthCheck::check()
{
    if (busy())
        return;
    look(true);
}

void HealthCheck::checkIfDue()
{
    if (busy() || !stage().isEmpty())
        return;
    if (m_checked.isValid() && m_checked.secsTo(QDateTime::currentDateTime()) < 20 * 60 * 60)
        return;
    look(false);
}

void HealthCheck::look(bool open)
{
    clearProgress();
    m_quiet = !open;
    if (open)
        setStage(QStringLiteral("looking"));
    run(asPerson(m_lookScript), 60000, [this](int, const QString &output) {
        // The output comes back trimmed, so the battery starts on a line of
        // its own.
        m_items = readLook(output + QLatin1Char('\n') + (m_batteryLook ? m_batteryLook() : batteryLook()),
                           QDateTime::currentDateTime(), core::noticeLevel(m_coreSettings));
        m_checked = QDateTime::currentDateTime();
        m_lastAttention = attention();
        QSettings settings(Organization, Settings);
        settings.setValue(QStringLiteral("health/checked"), m_checked);
        settings.setValue(QStringLiteral("health/attention"), m_lastAttention);
        settings.setValue(QStringLiteral("health/items"), itemList());
        qInfo().noquote() << QStringLiteral("%1: the health check found %2 to look at").arg(productName()).arg(attention());
        if (!m_quiet)
            setStage(QStringLiteral("done"));
        Q_EMIT changed();
    });
}

} // namespace splitrock
