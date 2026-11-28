#include <QCoreApplication>
#include <QTextStream>

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("DuoGuac"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));

    QTextStream out(stdout);
    out << "DuoGuac 0.1.0 (core library ready - dual-screen KDE Plasma UI coming in PR #3)\n";
    return 0;
}
