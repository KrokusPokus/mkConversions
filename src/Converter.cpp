#include "Converter.h"

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTimer>
#include <QUuid>

namespace {
constexpr qsizetype kMaxOutputBytes = 64 * 1024;   // keep only the tail of the process output
constexpr int       kMaxOutputLines = 5;           // number of those lines in the error report
constexpr int       kKillTimeoutMs  = 3000;

bool PathOccupied(const QString& sPath)
{
    const QFileInfo fi(sPath);
    return fi.exists() || fi.isSymLink();   // do not overwrite "broken" symlinks either
}
} // namespace

CConverter::CConverter(const QStringList& aFiles, const SConversion& conversion, QObject* pParent)
    : QObject(pParent)
    , m_aFiles(aFiles)
    , m_conversion(conversion)
{
}

CConverter::~CConverter()
{
    Abort();
}

void CConverter::Start()
{
    m_stats = {};
    for (const QString& sPath : std::as_const(m_aFiles)) {
        if (m_conversion.AcceptsSuffix(QFileInfo(sPath).suffix()))
            ++m_stats.nFilesFound;
    }
    emit StatsChanged();

    // Return to the event loop first so the dialog can fully set up its state
    QTimer::singleShot(0, this, &CConverter::ProcessNext);
}

void CConverter::RequestPause()
{
    if (!m_bFinished && !m_bAborted)
        m_bPauseRequested = true;
}

void CConverter::Resume()
{
    if (!m_bPauseRequested || m_pProcess)
        return;
    m_bPauseRequested = false;
    ProcessNext();
}

void CConverter::Abort()
{
    if (m_bAborted)
        return;
    m_bAborted = true;

    if (m_pProcess) {
        m_pProcess->disconnect(this);
        m_pProcess->kill();
        m_pProcess->waitForFinished(kKillTimeoutMs);
        delete m_pProcess;
        m_pProcess = nullptr;

        RemovePartFile();
    }
}

void CConverter::ProcessNext()
{
    if (m_bAborted || m_bFinished || m_pProcess)
        return;

    if (m_bPauseRequested) {
        emit Paused();
        return;
    }

    while (m_nIndex < m_aFiles.size()) {
        const QString sSource = m_aFiles.at(m_nIndex++);
        const QFileInfo fiSource(sSource);

        if (!m_conversion.AcceptsSuffix(fiSource.suffix()))
            continue;

        emit CurrentFileChanged(fiSource.fileName());

        const QString sTarget = m_conversion.TargetPathFor(sSource);
        if (PathOccupied(sTarget)) {
            AddError(tr("'%1': Target file '%2' already exists (skipped).")
                         .arg(fiSource.fileName(), QFileInfo(sTarget).fileName()));
            continue;
        }

        if (!fiSource.isFile()) {
            AddError(tr("File '%1' does not exist.").arg(sSource));
            continue;
        }

        if (m_conversion.fnCheckSource) {
            const QString sReason = m_conversion.fnCheckSource(sSource);
            if (!sReason.isEmpty()) {
                AddError(tr("'%1' skipped: %2").arg(fiSource.fileName(), sReason));
                continue;
            }
        }

        m_sCurrentSource = sSource;
        m_sCurrentTarget = sTarget;

        // The program writes a file with a harmless name in the target folder, given without a path: magick replaces
        // e.g. "%d" anywhere in the target path by a number and could overwrite an unrelated file.
        const QString sPartName = QStringLiteral(".mkConversions-%1.%2")
                                      .arg(QUuid::createUuid().toString(QUuid::Id128), m_conversion.sTargetExt);
        m_sPartFile = QFileInfo(sTarget).path() + QLatin1Char('/') + sPartName;
        m_bVerifying = false;
        StartProcess(m_conversion.sProgram, m_conversion.fnArgs(sSource, sPartName));
        return;     // continues in OnProcessFinished()/OnProcessError()
    }

    m_bFinished = true;
    m_sCurrentSource.clear();
    m_sCurrentTarget.clear();
    emit Finished();
}

void CConverter::StartProcess(const QString& sProgram, const QStringList& aArgs)
{
    m_baOutput.clear();
    m_pProcess = new QProcess(this);
    m_pProcess->setProcessChannelMode(QProcess::MergedChannels);
    m_pProcess->setStandardInputFile(QProcess::nullDevice());
    m_pProcess->setWorkingDirectory(QFileInfo(m_sPartFile).path());
    connect(m_pProcess, &QProcess::readyRead, this, [this]() {
        m_baOutput.append(m_pProcess->readAll());
        if (m_baOutput.size() > kMaxOutputBytes)
            m_baOutput.remove(0, m_baOutput.size() - kMaxOutputBytes);
    });
    connect(m_pProcess, &QProcess::finished, this, &CConverter::OnProcessFinished);
    connect(m_pProcess, &QProcess::errorOccurred, this, &CConverter::OnProcessError);
    m_pProcess->start(sProgram, aArgs);
}

void CConverter::DropProcess()
{
    m_pProcess->disconnect(this);
    m_pProcess->deleteLater();
    m_pProcess = nullptr;
}

void CConverter::OnProcessFinished(int nExitCode, QProcess::ExitStatus eStatus)
{
    if (!m_pProcess)
        return;
    m_baOutput.append(m_pProcess->readAll());
    DropProcess();

    const bool bExitOk = (eStatus == QProcess::NormalExit) && (nExitCode == 0);
    if (m_bVerifying) {
        FinishCurrent(!bExitOk || HasDamageMessage());
        return;
    }

    const QFileInfo fiPart(m_sPartFile);
    if (eStatus != QProcess::NormalExit)
        FailCurrent(tr("%1 crashed.").arg(m_conversion.sProgram));
    else if (nExitCode != 0)
        FailCurrent(tr("%1 exited with code %2.").arg(m_conversion.sProgram).arg(nExitCode));
    else if (!fiPart.isFile() || fiPart.size() == 0)
        FailCurrent(tr("No (or an empty) target file was created."));
    else if (m_conversion.bMessagesMeanDamage && HasDamageMessage())
        FinishCurrent(true);
    else if (m_conversion.bVerifySource) {
        m_bVerifying = true;
        StartProcess(QStringLiteral("ffmpeg"), VerifyArgs(m_sCurrentSource));
    }
    else
        FinishCurrent(false);
}

void CConverter::OnProcessError(QProcess::ProcessError eError)
{
    // All other error types also end in finished() and are handled there
    if (eError != QProcess::FailedToStart || !m_pProcess)
        return;
    const QString sError = m_pProcess->errorString();
    DropProcess();

    if (m_bVerifying)
        FinishCurrent(true);    // not verifiable -> keep the source to be on the safe side
    else
        FailCurrent(tr("%1 could not be started: %2").arg(m_conversion.sProgram, sError));
}

// Did the program print anything that points to a damaged source?
bool CConverter::HasDamageMessage() const
{
    const QList<QByteArray> aLines = m_baOutput.split('\n');
    for (const QByteArray& baLine : aLines) {
        // Faulty color profiles in PNG files are common and harmless ("iCCP: known incorrect sRGB profile")
        if (!baLine.trimmed().isEmpty() && !baLine.contains("iCCP:"))
            return true;
    }
    return false;
}

void CConverter::FinishCurrent(bool bSourceDamaged)
{
    // rename() does not overwrite: the target may have been created by someone else in the meantime
    if (PathOccupied(m_sCurrentTarget) || !QFile::rename(m_sPartFile, m_sCurrentTarget)) {
        m_baOutput.clear();
        FailCurrent(tr("Could not create the target file '%1'.").arg(QFileInfo(m_sCurrentTarget).fileName()));
        return;
    }
    ++m_stats.nFilesProcessed;
    m_stats.nSizeCreated += QFileInfo(m_sCurrentTarget).size();

    if (bSourceDamaged) {
        QString sMessage = tr("'%1' seems to be damaged, the result may be incomplete. The source file was kept.")
                               .arg(QFileInfo(m_sCurrentSource).fileName());
        const QString sTail = TailOfOutput();
        if (!sTail.isEmpty())
            sMessage += QLatin1Char('\n') + sTail;
        AddError(sMessage);
    }
    else {
        const qint64 nSourceSize = QFileInfo(m_sCurrentSource).size();
        QFile fSource(m_sCurrentSource);
        if (fSource.remove())
            m_stats.nSizeDeleted += nSourceSize;
        else
            AddError(tr("Could not delete '%1': %2").arg(m_sCurrentSource, fSource.errorString()));
    }
    NextFile();
}

void CConverter::FailCurrent(const QString& sDetails)
{
    RemovePartFile();

    QString sMessage = tr("Conversion of '%1' failed.").arg(QFileInfo(m_sCurrentSource).fileName()) + QLatin1Char(' ') + sDetails;
    const QString sTail = TailOfOutput();
    if (!sTail.isEmpty())
        sMessage += QLatin1Char('\n') + sTail;
    AddError(sMessage);
    NextFile();
}

void CConverter::NextFile()
{
    m_sCurrentSource.clear();
    m_sCurrentTarget.clear();
    m_sPartFile.clear();
    emit StatsChanged();
    ProcessNext();
}

void CConverter::RemovePartFile()
{
    if (!m_sPartFile.isEmpty() && PathOccupied(m_sPartFile))
        QFile::remove(m_sPartFile);
}

void CConverter::AddError(const QString& sMessage)
{
    m_aErrors.append(QStringLiteral("• ") + sMessage);
}

QString CConverter::TailOfOutput() const
{
    static const QRegularExpression s_reLineBreak(QStringLiteral("[\r\n]+"));

    QStringList aLines;
    const QStringList aAll = QString::fromLocal8Bit(m_baOutput).split(s_reLineBreak, Qt::SkipEmptyParts);
    for (qsizetype i = aAll.size() - 1; i >= 0 && aLines.size() < kMaxOutputLines; --i) {
        const QString sLine = aAll.at(i).trimmed();
        if (!sLine.isEmpty())
            aLines.prepend(QStringLiteral("    ") + sLine);
    }
    return aLines.join(QLatin1Char('\n'));
}
