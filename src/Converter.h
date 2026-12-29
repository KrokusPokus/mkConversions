#ifndef CONVERTER_H
#define CONVERTER_H

#include "Conversions.h"

#include <QObject>
#include <QProcess>
#include <QStringList>

// Processes the file list asynchronously.
// One external process per file does the conversion, for some conversions a second one checks the source for
// damage before it is deleted. The target is written under a temporary name and renamed at the end. Pause takes effect between two
// files, abort cleanly terminates the running process.
class CConverter : public QObject
{
    Q_OBJECT

public:
    struct SStats {
        int    nFilesFound     = 0;
        int    nFilesProcessed = 0;
        qint64 nSizeDeleted    = 0;
        qint64 nSizeCreated    = 0;
    };

    CConverter(const QStringList& aFiles, const SConversion& conversion, QObject* pParent = nullptr);
    ~CConverter() override;

    void Start();
    void RequestPause();    // takes effect once the current file is done
    void Resume();
    void Abort();           // terminate the running process, delete the partial target file

    const SStats&      Stats()  const { return m_stats; }
    const QStringList& Errors() const { return m_aErrors; }

signals:
    void CurrentFileChanged(const QString& sFileName);
    void StatsChanged();
    void Paused();
    void Finished();

private:
    void ProcessNext();
    void OnProcessFinished(int nExitCode, QProcess::ExitStatus eStatus);
    void OnProcessError(QProcess::ProcessError eError);
    void StartProcess(const QString& sProgram, const QStringList& aArgs);
    void DropProcess();
    void FailCurrent(const QString& sDetails);
    void FinishCurrent(bool bSourceDamaged);    // converted: rename the target; delete the source unless damaged
    void NextFile();
    void RemovePartFile();
    bool HasDamageMessage() const;
    void AddError(const QString& sMessage);
    QString TailOfOutput() const;

    QStringList       m_aFiles;
    const SConversion m_conversion;
    SStats            m_stats;
    QStringList       m_aErrors;

    qsizetype         m_nIndex = 0;
    QProcess*         m_pProcess = nullptr;
    QString           m_sCurrentSource;
    QString           m_sCurrentTarget;
    QString           m_sPartFile;              // the target while it is being written
    bool              m_bVerifying = false;     // the running process is the check of the source
    QByteArray        m_baOutput;

    bool              m_bPauseRequested = false;
    bool              m_bAborted = false;
    bool              m_bFinished = false;
};

#endif // CONVERTER_H
