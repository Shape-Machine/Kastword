// SPDX-FileCopyrightText: 2026 Sri Rang
// SPDX-License-Identifier: GPL-3.0-or-later

#include "AppController.h"

#include <KConfigGroup>
#include <KLocalizedString>
#include <QBuffer>
#include <QFile>
#include <QMutex>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTest>
#include <algorithm>
#include <atomic>
#include <memory>
#include <sodium.h>
#include <stdexcept>
#include <utility>

class FakeAudioCapture final : public AudioCapture {
public:
  ~FakeAudioCapture() override {
    if (destroyed)
      *destroyed = true;
  }

  bool start(QString *error) override {
    if (!startResult || !selectedDeviceAvailable()) {
      *error = startError;
      return false;
    }
    recording = true;
    if (selectedId.isEmpty()) {
      const auto found =
          std::find_if(inputs.cbegin(), inputs.cend(),
                       [](const AudioInputDevice &input) { return input.isDefault; });
      startedDeviceId = found == inputs.cend() ? inputs.constFirst().id : found->id;
    } else {
      startedDeviceId = selectedId;
    }
    return true;
  }

  QByteArray stop() override {
    recording = false;
    return audio;
  }

  bool isRecording() const override { return recording; }
  void setMonitoringEnabled(bool enabled) override {
    monitoringRequestedValue = enabled;
    monitoring = enabled && !recording;
  }
  bool monitoringRequested() const override { return monitoringRequestedValue; }
  QList<AudioInputDevice> audioInputs() const override { return inputs; }
  QString selectedDeviceId() const override { return selectedId; }
  void setSelectedDeviceId(const QString &id) override {
    if (selectedId == id)
      return;
    selectedId = id;
    emit audioInputsChanged();
  }
  bool selectedDeviceAvailable() const override {
    if (selectedId == AudioCapture::noDeviceId())
      return false;
    if (selectedId.isEmpty())
      return !inputs.isEmpty();
    return std::any_of(inputs.cbegin(), inputs.cend(),
                       [this](const AudioInputDevice &input) { return input.id == selectedId; });
  }
  QString effectiveDeviceDescription() const override {
    if (inputs.isEmpty())
      return {};
    if (selectedId.isEmpty()) {
      const auto found =
          std::find_if(inputs.cbegin(), inputs.cend(),
                       [](const AudioInputDevice &input) { return input.isDefault; });
      return found == inputs.cend() ? inputs.constFirst().description : found->description;
    }
    const auto found =
        std::find_if(inputs.cbegin(), inputs.cend(),
                     [this](const AudioInputDevice &input) { return input.id == selectedId; });
    return found == inputs.cend() ? QString() : found->description;
  }
  void setInputs(QList<AudioInputDevice> value) {
    inputs = std::move(value);
    emit audioInputsChanged();
  }
  void reportLevel(qreal level) { emit levelChanged(level); }
  void fail(const QString &error) {
    recording = false;
    emit captureFailed(error);
  }

  bool startResult = true;
  bool recording = false;
  bool monitoring = false;
  bool monitoringRequestedValue = false;
  QString startError = QStringLiteral("Microphone unavailable.");
  QByteArray audio = QByteArrayLiteral("captured audio");
  QList<AudioInputDevice> inputs = {
      {QStringLiteral("built-in"), QStringLiteral("Built-in Microphone"), true},
      {QStringLiteral("headset"), QStringLiteral("USB Headset"), false},
  };
  QString selectedId;
  QString startedDeviceId;
  bool *destroyed = nullptr;
};

class FakeTextOutput final : public TextOutput {
public:
  ~FakeTextOutput() override {
    if (destroyed)
      *destroyed = true;
  }

  QString deliver(const QString &text, bool autoPaste) override {
    deliveredText = text;
    deliveredWithAutoPaste = autoPaste;
    return result;
  }
  void setPasteShortcuts(PasteShortcuts shortcuts) override {
    configuredPasteShortcuts = shortcuts;
  }
  void forget(const QString &text) override { forgottenText = text; }
  void reportDeliveryStatus(const QString &status) { emit deliveryStatus(status); }
  void reportDeliveryFailure(const QString &status) {
    emit deliveryStatus(status);
    emit deliveryFailed(status);
  }

  QString deliveredText;
  bool deliveredWithAutoPaste = false;
  PasteShortcuts configuredPasteShortcuts = ShiftInsert;
  QString result = QStringLiteral("Delivered.");
  QString forgottenText;
  bool *destroyed = nullptr;
};

class ControllerHistoryKeyProvider final : public HistoryKeyProvider {
public:
  void loadOrCreate(QObject *, LoadCallback callback) override {
    callback(QByteArray(crypto_aead_xchacha20poly1305_ietf_KEYBYTES, 'h'), {});
  }
  void remove(QObject *, RemoveCallback callback) override { callback(true, {}); }
};

class ControllerDeferredHistoryKeyProvider final : public HistoryKeyProvider {
public:
  void loadOrCreate(QObject *, LoadCallback callback) override {
    pendingLoad = std::move(callback);
  }
  void remove(QObject *, RemoveCallback callback) override { callback(true, {}); }

  LoadCallback pendingLoad;
};

class FakeDesktopIntegration final : public DesktopIntegration {
public:
  void configureShortcut(QAction *action, const QList<QKeySequence> &shortcuts) override {
    configuredAction = action;
    configuredShortcuts = shortcuts;
  }
  QList<QKeySequence> shortcuts(QAction *) const override { return currentShortcuts; }
  bool setShortcuts(QAction *, const QList<QKeySequence> &shortcuts, bool autoload) override {
    migratedShortcuts = shortcuts;
    migratedWithAutoload = autoload;
    if (shortcutChangeAccepted)
      currentShortcuts = shortcuts;
    return shortcutChangeAccepted;
  }
  void watchShortcutChanges(QAction *, std::function<void(const QKeySequence &)> handler) override {
    shortcutChangedHandler = std::move(handler);
  }
  void reportShortcutChange(const QKeySequence &shortcut) {
    currentShortcuts = shortcut.isEmpty() ? QList<QKeySequence>{} : QList<QKeySequence>{shortcut};
    shortcutChangedHandler(shortcut);
  }
  void cleanShortcutComponent(const QString &component) override { cleanedComponent = component; }
  void showNotification(NotificationKind kind, const QString &title, const QString &text,
                        const QString &iconName, bool persistent) override {
    notifications.append({kind, title, text, iconName, persistent});
  }
  void closeStatusNotification() override { ++closeCount; }
  void revealFile(const QString &path, OpenCallback callback) override {
    revealedFile = path;
    if (callback)
      callback(fileOpenAccepted);
  }
  void openDirectory(const QString &path, OpenCallback callback) override {
    openedDirectory = path;
    if (callback)
      callback(fileOpenAccepted);
  }

  struct Notification {
    NotificationKind kind;
    QString title;
    QString text;
    QString iconName;
    bool persistent;
  };
  QAction *configuredAction = nullptr;
  QList<QKeySequence> configuredShortcuts;
  QList<QKeySequence> currentShortcuts;
  QList<QKeySequence> migratedShortcuts;
  bool migratedWithAutoload = true;
  bool shortcutChangeAccepted = true;
  bool fileOpenAccepted = true;
  std::function<void(const QKeySequence &)> shortcutChangedHandler;
  QString cleanedComponent;
  QList<Notification> notifications;
  int closeCount = 0;
  QString revealedFile;
  QString openedDirectory;
};

class FakeAudioBackend final : public AudioCaptureBackend {
public:
  explicit FakeAudioBackend(QIODevice *device) : m_device(device) {}
  QIODevice *start() override { return m_device; }
  void stop() override {}
  QAudio::Error error() const override { return currentError; }
  void fail(QAudio::Error error) {
    currentError = error;
    emit stateChanged(QAudio::StoppedState);
  }

  QIODevice *m_device;
  QAudio::Error currentError = QAudio::NoError;
};

class AppControllerTest final : public QObject {
  Q_OBJECT

private slots:
  void initTestCase();
  void init();
  void startsRecording();
  void reportsMicrophoneFailure();
  void recoversFromCaptureFailure();
  void completesDictationFlow();
  void savesOnlySuccessfulNonEmptyDictationsToEnabledHistory();
  void reportsHistorySaveFailureWithoutBlockingDelivery();
  void reportsHistoryStillOpeningWithoutBlockingDelivery();
  void recoversFromTranscriptionFailure();
  void ignoresEmptyTranscription();
  void recoversFromTranscriptionException();
  void serializesTranscriptionAndSnapshotsSettings();
  void ownsInjectedDependencies();
  void rejectsToggleWhileTranscribing();
  void forwardsAudioLevel();
  void monitorsSelectedAudioInput();
  void emitsSettingChangesOnlyWhenValuesChange();
  void defaultsToPrivateOutputAndConfigurableRecordingLimit();
  void configuresPasteShortcuts();
  void selectsAndPersistsAudioInput();
  void followsSystemDefaultAudioInputChanges();
  void recoversAudioInputWithoutSilentFallback();
  void copiesText();
  void copiesTranscript();
  void forgetsTranscript();
  void clampsRecordingLimit();
  void reportsAsynchronousDeliveryStatus();
  void boundsCapturedAudioBuffer();
  void convertsModelUrlsToLocalPaths();
  void supportsMultilingualModels();
  void migratesUnsupportedLanguageSetting();
  void disablesDictationUntilModelIsReady();
  void restrictsLanguageForLocalEnglishOnlyModel();
  void stopsRecordingWhenActiveModelDisappears();
  void reportsModelVerificationAndReadiness();
  void retriesRejectedShortcutMigration();
  void configuresDesktopIntegrationAndReportsFailures();
  void suppressesProgressNotificationsWhenDisabled();
  void reportsAutomaticPasteFailuresToDesktop_data();
  void reportsAutomaticPasteFailuresToDesktop();
  void presentsTrayStates_data();
  void presentsTrayStates();
  void reportsInjectedAudioDiscoveryAndBackendErrors_data();
  void reportsInjectedAudioDiscoveryAndBackendErrors();
  void ignoresStaleAudioInputSignals();
  void pausesMonitoringWhileRecording();
  void activatesAndTogglesApplicationWindow();
};

void AppControllerTest::initTestCase() {
  KLocalizedString::setApplicationDomain("kastword");
  QStandardPaths::setTestModeEnabled(true);
}

void AppControllerTest::init() {
  QFile::remove(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) +
                QStringLiteral("/kastwordrc"));
}

void AppControllerTest::startsRecording() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *audioPtr = audio.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy stateChanged(&controller, &AppController::stateChanged);

  controller.toggle();

  QCOMPARE(controller.state(), AppController::State::Recording);
  QVERIFY(audioPtr->recording);
  QCOMPARE(stateChanged.count(), 1);
  QVERIFY(controller.status().contains(controller.shortcutText()));
}

void AppControllerTest::monitorsSelectedAudioInput() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  AppController controller(
      std::move(audio), std::make_unique<FakeTextOutput>(),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  controller.setAudioInputMonitoringEnabled(true);
  QVERIFY(audioPtr->monitoringRequestedValue);
  QVERIFY(audioPtr->monitoring);
  controller.setAudioInputMonitoringEnabled(false);
  QVERIFY(!audioPtr->monitoringRequestedValue);
  QVERIFY(!audioPtr->monitoring);
}

void AppControllerTest::reportsMicrophoneFailure() {
  auto audio = std::make_unique<FakeAudioCapture>();
  audio->startResult = false;
  auto output = std::make_unique<FakeTextOutput>();
  auto *audioPtr = audio.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  controller.toggle();

  QCOMPARE(controller.state(), AppController::State::Idle);
  QCOMPARE(controller.status(), audioPtr->startError);
  QVERIFY(!audioPtr->recording);
}

void AppControllerTest::recoversFromCaptureFailure() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *audioPtr = audio.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  controller.toggle();
  audioPtr->reportLevel(0.75);
  audioPtr->fail(QStringLiteral("The microphone was disconnected."));

  QCOMPARE(controller.state(), AppController::State::Idle);
  QCOMPARE(controller.status(), QStringLiteral("The microphone was disconnected."));
  QCOMPARE(controller.level(), 0.0);
}

void AppControllerTest::completesDictationFlow() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &audioData, const QString &, const QString &) {
        if (audioData != QByteArrayLiteral("captured audio"))
          return qMakePair(QString(), QStringLiteral("Unexpected test audio."));
        return qMakePair(QStringLiteral("hello world"), QString());
      },
      false);
  controller.setAutoPaste(true);
  QSignalSpy transcriptChanged(&controller, &AppController::transcriptChanged);

  controller.toggle();
  controller.toggle();

  QTRY_COMPARE(controller.state(), AppController::State::Success);
  QCOMPARE(controller.transcript(), QStringLiteral("hello world"));
  QCOMPARE(outputPtr->deliveredText, QStringLiteral("hello world"));
  QVERIFY(outputPtr->deliveredWithAutoPaste);
  QCOMPARE(controller.status(), outputPtr->result);
  QCOMPARE(transcriptChanged.count(), 1);
  QTRY_COMPARE_WITH_TIMEOUT(controller.state(), AppController::State::Idle, 2000);
}

void AppControllerTest::savesOnlySuccessfulNonEmptyDictationsToEnabledHistory() {
  QTemporaryDir directory;
  auto history =
      std::make_unique<DictationHistory>(directory.filePath(QStringLiteral("history.enc")),
                                         std::make_unique<ControllerHistoryKeyProvider>());
  auto *historyPtr = history.get();
  historyPtr->enable();
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("saved locally"), QString());
      },
      false, false, nullptr, {}, {}, std::move(history));

  controller.toggle();
  controller.toggle();
  QTRY_COMPARE(historyPtr->entries().size(), 1);
  QCOMPARE(historyPtr->entries().constFirst().toMap().value(QStringLiteral("text")),
           QStringLiteral("saved locally"));
}

void AppControllerTest::reportsHistorySaveFailureWithoutBlockingDelivery() {
  QTemporaryDir directory;
  auto history = std::make_unique<DictationHistory>(
      directory.filePath(QStringLiteral("history.enc")),
      std::make_unique<ControllerHistoryKeyProvider>(), DictationHistory::Clock{},
      [](const QString &, const QByteArray &, QString *error) {
        *error = QStringLiteral("Storage unavailable");
        return false;
      });
  auto *historyPtr = history.get();
  historyPtr->enable();
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("delivered but unsaved"), QString());
      },
      false, false, nullptr, {}, {}, std::move(history));

  controller.toggle();
  controller.toggle();
  QTRY_COMPARE(controller.state(), AppController::State::Success);
  QCOMPARE(outputPtr->deliveredText, QStringLiteral("delivered but unsaved"));
  QVERIFY(controller.status().contains(QStringLiteral("History was not saved")));
  QVERIFY(controller.status().contains(QStringLiteral("Storage unavailable")));
}

void AppControllerTest::reportsHistoryStillOpeningWithoutBlockingDelivery() {
  QTemporaryDir directory;
  auto keys = std::make_unique<ControllerDeferredHistoryKeyProvider>();
  auto *keysPtr = keys.get();
  auto history = std::make_unique<DictationHistory>(
      directory.filePath(QStringLiteral("history.enc")), std::move(keys));
  auto *historyPtr = history.get();
  historyPtr->enable();
  QVERIFY(historyPtr->busy());
  QVERIFY(keysPtr->pendingLoad);
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("delivered while opening"), QString());
      },
      false, false, nullptr, {}, {}, std::move(history));

  controller.toggle();
  controller.toggle();
  QTRY_COMPARE(controller.state(), AppController::State::Success);
  QCOMPARE(outputPtr->deliveredText, QStringLiteral("delivered while opening"));
  QVERIFY(controller.status().contains(QStringLiteral("History was not saved")));
  QVERIFY(controller.status().contains(QStringLiteral("Opening KDE Wallet")));
}

void AppControllerTest::recoversFromTranscriptionFailure() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QString(), QStringLiteral("Transcription failed deterministically."));
      },
      false);

  controller.toggle();
  controller.toggle();

  QTRY_COMPARE(controller.state(), AppController::State::Idle);
  QCOMPARE(controller.status(), QStringLiteral("Transcription failed deterministically."));
  QVERIFY(outputPtr->deliveredText.isEmpty());
}

void AppControllerTest::ignoresEmptyTranscription() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("   "), QString());
      },
      false);

  controller.toggle();
  controller.toggle();

  QTRY_COMPARE(controller.state(), AppController::State::Idle);
  QCOMPARE(controller.status(), QStringLiteral("No speech detected."));
  QVERIFY(controller.transcript().isEmpty());
  QVERIFY(outputPtr->deliveredText.isEmpty());
}

void AppControllerTest::recoversFromTranscriptionException() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) -> QPair<QString, QString> {
        throw std::runtime_error("deterministic worker failure");
      },
      false);

  controller.toggle();
  controller.toggle();

  QTRY_COMPARE(controller.state(), AppController::State::Idle);
  QVERIFY(controller.status().contains(QStringLiteral("deterministic worker failure")));
  QVERIFY(outputPtr->deliveredText.isEmpty());
}

void AppControllerTest::serializesTranscriptionAndSnapshotsSettings() {
  std::atomic_bool firstStarted = false;
  QSemaphore allowFirstCompletion;
  QMutex resultsMutex;
  QStringList models;
  QList<QThread *> threads;
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [&firstStarted, &allowFirstCompletion, &resultsMutex, &models,
       &threads](const QByteArray &, const QString &model, const QString &) {
        QMutexLocker locker(&resultsMutex);
        models.append(model);
        threads.append(QThread::currentThread());
        const bool firstCall = models.size() == 1;
        locker.unlock();
        if (firstCall) {
          firstStarted.store(true);
          allowFirstCompletion.acquire();
        }
        return qMakePair(QStringLiteral("dictation"), QString());
      },
      false);
  auto unblockWorker = qScopeGuard([&allowFirstCompletion] { allowFirstCompletion.release(); });
  controller.setModelPath(QStringLiteral("first-model.bin"));

  controller.toggle();
  controller.toggle();
  QTRY_VERIFY_WITH_TIMEOUT(firstStarted.load(), 5000);
  controller.setModelPath(QStringLiteral("second-model.bin"));
  allowFirstCompletion.release();
  unblockWorker.dismiss();
  QTRY_COMPARE(controller.state(), AppController::State::Success);

  controller.toggle();
  controller.toggle();
  QTRY_COMPARE(controller.state(), AppController::State::Success);

  QMutexLocker locker(&resultsMutex);
  QCOMPARE(models.size(), 2);
  QCOMPARE(models,
           QStringList({QStringLiteral("first-model.bin"), QStringLiteral("second-model.bin")}));
  QCOMPARE(threads.at(0), threads.at(1));
  QVERIFY(threads.at(0) != QThread::currentThread());
}

void AppControllerTest::ownsInjectedDependencies() {
  bool audioDestroyed = false;
  bool outputDestroyed = false;
  {
    auto audio = std::make_unique<FakeAudioCapture>();
    auto output = std::make_unique<FakeTextOutput>();
    audio->destroyed = &audioDestroyed;
    output->destroyed = &outputDestroyed;
    AppController controller(
        std::move(audio), std::move(output),
        [](const QByteArray &, const QString &, const QString &) {
          return QPair<QString, QString>();
        },
        false);
  }

  QVERIFY(audioDestroyed);
  QVERIFY(outputDestroyed);
}

void AppControllerTest::rejectsToggleWhileTranscribing() {
  QSemaphore transcriptionStarted;
  QSemaphore allowCompletion;
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [&transcriptionStarted, &allowCompletion](const QByteArray &, const QString &,
                                                const QString &) {
        transcriptionStarted.release();
        allowCompletion.acquire();
        return qMakePair(QStringLiteral("done"), QString());
      },
      false);

  controller.toggle();
  controller.toggle();
  QTRY_VERIFY(transcriptionStarted.available() > 0);
  transcriptionStarted.acquire();
  controller.toggle();

  QCOMPARE(controller.state(), AppController::State::Transcribing);
  QCOMPARE(controller.status(), QStringLiteral("Transcription is already in progress."));
  allowCompletion.release();
  QTRY_COMPARE(controller.state(), AppController::State::Success);
}

void AppControllerTest::forwardsAudioLevel() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *audioPtr = audio.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy levelChanged(&controller, &AppController::levelChanged);

  audioPtr->reportLevel(0.625);

  QCOMPARE(controller.level(), 0.625);
  QCOMPARE(levelChanged.count(), 1);
}

void AppControllerTest::emitsSettingChangesOnlyWhenValuesChange() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy languageChanged(&controller, &AppController::languageChanged);
  QSignalSpy autoPasteChanged(&controller, &AppController::autoPasteChanged);
  QSignalSpy pasteShortcutsChanged(&controller, &AppController::pasteShortcutsChanged);

  controller.setLanguage(QStringLiteral("nl"));
  controller.setLanguage(QStringLiteral("nl"));
  controller.setAutoPaste(!controller.autoPaste());
  controller.setPasteCtrlV(true);
  controller.setPasteCtrlV(true);

  QCOMPARE(controller.language(), QStringLiteral("nl"));
  QCOMPARE(languageChanged.count(), 1);
  QCOMPARE(autoPasteChanged.count(), 1);
  QCOMPARE(pasteShortcutsChanged.count(), 1);
}

void AppControllerTest::defaultsToPrivateOutputAndConfigurableRecordingLimit() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy limitChanged(&controller, &AppController::recordingLimitMinutesChanged);

  QVERIFY(!controller.autoPaste());
  QVERIFY(!controller.pasteCtrlV());
  QVERIFY(!controller.pasteCtrlShiftV());
  QVERIFY(controller.pasteShiftInsert());
  QCOMPARE(outputPtr->configuredPasteShortcuts,
           TextOutput::PasteShortcuts(TextOutput::ShiftInsert));
  QCOMPARE(controller.recordingLimitMinutes(), 5);
  controller.setRecordingLimitMinutes(12);
  QCOMPARE(controller.recordingLimitMinutes(), 12);
  QCOMPARE(limitChanged.count(), 1);
}

void AppControllerTest::configuresPasteShortcuts() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy changed(&controller, &AppController::pasteShortcutsChanged);

  controller.setPasteCtrlV(true);
  controller.setPasteCtrlShiftV(true);
  controller.setPasteShiftInsert(false);

  QVERIFY(controller.pasteCtrlV());
  QVERIFY(controller.pasteCtrlShiftV());
  QVERIFY(!controller.pasteShiftInsert());
  QCOMPARE(outputPtr->configuredPasteShortcuts,
           TextOutput::PasteShortcuts(TextOutput::CtrlV | TextOutput::CtrlShiftV));
  QCOMPARE(changed.count(), 3);

  controller.setPasteCtrlV(false);
  controller.setPasteCtrlShiftV(false);
  QVERIFY(!controller.pasteCtrlV());
  QVERIFY(controller.pasteCtrlShiftV());
  QCOMPARE(outputPtr->configuredPasteShortcuts, TextOutput::PasteShortcuts(TextOutput::CtrlShiftV));
  QCOMPARE(changed.count(), 5);

  KConfig config(QStringLiteral("kastwordrc"));
  const KConfigGroup group(&config, QStringLiteral("General"));
  QCOMPARE(group.readEntry("PasteShortcuts", 0), int(TextOutput::CtrlShiftV));
}

void AppControllerTest::selectsAndPersistsAudioInput() {
  QCOMPARE(AudioCapture::encodedDeviceId(QByteArray("backend/id\0\xff", 12)),
           QStringLiteral("YmFja2VuZC9pZAD_"));

  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("done"), QString());
      },
      false);

  QCOMPARE(controller.audioInputs().size(), 4);
  QCOMPARE(controller.audioInputId(), QString());
  QCOMPARE(controller.audioInputStatus(), QStringLiteral("Using Built-in Microphone"));
  QCOMPARE(controller.audioInputs().constFirst().toMap().value(QStringLiteral("name")).toString(),
           QStringLiteral("None"));
  QCOMPARE(controller.audioInputs().at(1).toMap().value(QStringLiteral("name")).toString(),
           QStringLiteral("System default (Built-in Microphone)"));
  controller.setAudioInputId(AudioCapture::noDeviceId());
  QVERIFY(!controller.audioInputReady());
  QCOMPARE(controller.audioInputStatus(),
           QStringLiteral("No audio input is selected. Choose an input to enable dictation."));
  controller.setAudioInputId(QStringLiteral("headset"));
  QCOMPARE(controller.audioInputId(), QStringLiteral("headset"));
  QCOMPARE(controller.audioInputStatus(), QStringLiteral("Using USB Headset"));
  QVERIFY(controller.audioInputReady());
  QCOMPARE(audioPtr->selectedId, QStringLiteral("headset"));
  controller.toggle();
  QCOMPARE(audioPtr->startedDeviceId, QStringLiteral("headset"));
  controller.toggle();
  QTRY_VERIFY(!controller.isTranscribing());
  QCOMPARE(controller.state(), AppController::State::Success);
  controller.setAudioInputId(QString());
  QCOMPARE(controller.audioInputId(), QString());
  controller.setAudioInputId(QStringLiteral("headset"));
  QCOMPARE(controller.audioInputId(), QStringLiteral("headset"));

  KConfig config(QStringLiteral("kastwordrc"));
  const KConfigGroup group(&config, QStringLiteral("General"));
  QCOMPARE(group.readEntry("AudioInputId", QString()), QStringLiteral("headset"));

  auto restoredAudio = std::make_unique<FakeAudioCapture>();
  auto *restoredAudioPtr = restoredAudio.get();
  AppController restored(
      std::move(restoredAudio), std::make_unique<FakeTextOutput>(),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QCOMPARE(restored.audioInputId(), QStringLiteral("headset"));
  QCOMPARE(restoredAudioPtr->selectedId, QStringLiteral("headset"));
}

void AppControllerTest::followsSystemDefaultAudioInputChanges() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  AppController controller(
      std::move(audio), std::make_unique<FakeTextOutput>(),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  QCOMPARE(controller.audioInputId(), QString());
  QCOMPARE(controller.audioInputStatus(), QStringLiteral("Using Built-in Microphone"));

  audioPtr->setInputs({
      {QStringLiteral("built-in"), QStringLiteral("Built-in Microphone"), false},
      {QStringLiteral("dock"), QStringLiteral("Dock Microphone"), true},
  });

  QCOMPARE(controller.audioInputId(), QString());
  QCOMPARE(controller.audioInputStatus(), QStringLiteral("Using Dock Microphone"));
  QCOMPARE(controller.audioInputs().at(1).toMap().value(QStringLiteral("name")).toString(),
           QStringLiteral("System default (Dock Microphone)"));

  controller.toggle();
  QCOMPARE(audioPtr->startedDeviceId, QStringLiteral("dock"));
}

void AppControllerTest::recoversAudioInputWithoutSilentFallback() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  controller.setAudioInputId(QStringLiteral("headset"));
  QVERIFY(controller.audioInputReady());
  QVERIFY(controller.shortcutAction()->isEnabled());
  QVERIFY(controller.dictationActionEnabled());

  controller.toggle();
  QVERIFY(audioPtr->recording);
  audioPtr->setInputs({{QStringLiteral("built-in"), QStringLiteral("Built-in Microphone"), true}});
  QVERIFY(!controller.audioInputReady());
  QCOMPARE(controller.audioInputId(), QStringLiteral("headset"));
  QVERIFY(controller.audioInputStatus().contains(QStringLiteral("unavailable")));
  QVERIFY(controller.shortcutAction()->isEnabled());
  controller.toggle();
  QVERIFY(!audioPtr->recording);
  QTRY_VERIFY(!controller.isTranscribing());
  QVERIFY(controller.shortcutAction()->isEnabled());
  QVERIFY(!controller.dictationActionEnabled());
  QSignalSpy audioInputSetupRequested(&controller, &AppController::audioInputSetupRequested);
  controller.toggle();
  QCOMPARE(audioInputSetupRequested.count(), 1);
  QVERIFY(!audioPtr->recording);
  QVERIFY(controller.status().contains(QStringLiteral("unavailable")));

  const QVariantList unavailableInputs = controller.audioInputs();
  QCOMPARE(unavailableInputs.constLast().toMap().value(QStringLiteral("id")).toString(),
           QStringLiteral("headset"));
  QVERIFY(!unavailableInputs.constLast().toMap().value(QStringLiteral("available")).toBool());

  audioPtr->setInputs({
      {QStringLiteral("built-in"), QStringLiteral("Dock Microphone"), true},
      {QStringLiteral("headset"), QStringLiteral("USB Headset"), false},
  });
  QVERIFY(controller.audioInputReady());
  QCOMPARE(controller.audioInputId(), QStringLiteral("headset"));
  QVERIFY(controller.shortcutAction()->isEnabled());
  QVERIFY(controller.dictationActionEnabled());

  controller.setAudioInputId(QString());
  QCOMPARE(controller.audioInputStatus(), QStringLiteral("Using Dock Microphone"));
  controller.toggle();
  controller.setAudioInputId(QStringLiteral("headset"));
  QCOMPARE(controller.audioInputId(), QString());
}

void AppControllerTest::forgetsTranscript() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("sensitive text"), QString());
      },
      false);
  controller.toggle();
  controller.toggle();
  QTRY_COMPARE(controller.transcript(), QStringLiteral("sensitive text"));

  controller.forgetTranscript();

  QCOMPARE(outputPtr->forgottenText, QStringLiteral("sensitive text"));
  QVERIFY(controller.transcript().isEmpty());
  QCOMPARE(controller.status(), QStringLiteral("Cleared from Kastword and matching current "
                                               "clipboards. Clipboard history may retain it."));
}

void AppControllerTest::copiesTranscript() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("copy me"), QString());
      },
      false);
  controller.toggle();
  controller.toggle();
  QTRY_COMPARE(controller.transcript(), QStringLiteral("copy me"));
  outputPtr->deliveredText.clear();

  controller.copyTranscript();

  QCOMPARE(outputPtr->deliveredText, QStringLiteral("copy me"));
  QVERIFY(!outputPtr->deliveredWithAutoPaste);
  QCOMPARE(controller.status(), QStringLiteral("Delivered."));
}

void AppControllerTest::copiesText() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(std::move(audio), std::move(output), {}, false);

  controller.copyText(QStringLiteral("https://example.test/model.bin"));

  QCOMPARE(outputPtr->deliveredText, QStringLiteral("https://example.test/model.bin"));
  QVERIFY(!outputPtr->deliveredWithAutoPaste);
  QCOMPARE(controller.status(), QStringLiteral("Delivered."));
}

void AppControllerTest::clampsRecordingLimit() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy changed(&controller, &AppController::recordingLimitMinutesChanged);

  controller.setRecordingLimitMinutes(0);
  QCOMPARE(controller.recordingLimitMinutes(), 1);
  controller.setRecordingLimitMinutes(100);
  QCOMPARE(controller.recordingLimitMinutes(), 60);
  controller.setRecordingLimitMinutes(60);
  QCOMPARE(changed.count(), 2);
}

void AppControllerTest::reportsAsynchronousDeliveryStatus() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);
  QSignalSpy changed(&controller, &AppController::statusChanged);

  outputPtr->reportDeliveryStatus(QStringLiteral("Automatic paste helper crashed."));

  QCOMPARE(controller.status(), QStringLiteral("Automatic paste helper crashed."));
  QCOMPARE(changed.count(), 1);
}

void AppControllerTest::boundsCapturedAudioBuffer() {
  QAudioFormat format;
  format.setSampleRate(16000);
  format.setChannelCount(1);
  format.setSampleFormat(QAudioFormat::Int16);
  CapturedAudioBuffer buffer;
  buffer.configure(format, 1);
  const qsizetype limit = 16000 * qsizetype(sizeof(qint16));

  QVERIFY(buffer.append(QByteArray(limit, '\0')));
  QCOMPARE(buffer.size(), limit);
  QVERIFY(!buffer.append(QByteArray(1, '\0')));
  QCOMPARE(buffer.size(), qsizetype(0));

  QVERIFY(buffer.append(QByteArray(1600 * qsizetype(sizeof(qint16)), '\0')));
  QVERIFY(!buffer.takeForWhisper().isEmpty());
  QCOMPARE(buffer.size(), qsizetype(0));
}

void AppControllerTest::convertsModelUrlsToLocalPaths() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  const QStringList paths = {QStringLiteral("/tmp/My Model.bin"),
                             QStringLiteral("/tmp/100% model.bin"),
                             QStringLiteral("/tmp/日本語モデル.bin")};
  for (const QString &path : paths) {
    controller.setModelUrl(QUrl::fromLocalFile(path));
    QCOMPARE(controller.modelPath(), path);
  }

  controller.setModelUrl(QUrl(QStringLiteral("https://example.test/model.bin")));
  QCOMPARE(controller.modelPath(), paths.constLast());
}

void AppControllerTest::supportsMultilingualModels() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  const QVariantList languages = controller.availableLanguages();
  QCOMPARE(languages.size(), 8);
  QCOMPARE(languages.constFirst().toMap().value(QStringLiteral("code")).toString(),
           QStringLiteral("en"));
  QCOMPARE(languages.constFirst().toMap().value(QStringLiteral("name")).toString(),
           QStringLiteral("English"));

  controller.setLanguage(QStringLiteral("nl"));
  QCOMPARE(controller.language(), QStringLiteral("nl"));
  controller.setLanguage(QStringLiteral("unsupported"));
  QCOMPARE(controller.language(), QStringLiteral("en"));
}

void AppControllerTest::migratesUnsupportedLanguageSetting() {
  {
    KConfig config(QStringLiteral("kastwordrc"));
    KConfigGroup group(&config, QStringLiteral("General"));
    group.writeEntry("Language", QStringLiteral("unsupported"));
    group.sync();
  }

  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false);

  QCOMPARE(controller.language(), QStringLiteral("en"));
  KConfig config(QStringLiteral("kastwordrc"));
  const KConfigGroup group(&config, QStringLiteral("General"));
  QCOMPARE(group.readEntry("Language", QString()), QStringLiteral("en"));
}

void AppControllerTest::disablesDictationUntilModelIsReady() {
  QTemporaryDir directory;
  auto network = std::make_unique<QNetworkAccessManager>();
  auto manager = std::make_unique<ModelManager>(
      QList<ModelCatalogEntry>{}, directory.filePath(QStringLiteral("managed")), network.get(),
      nullptr, [](const QString &) { return ModelManager::ModelValidationResult{true, false}; });
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false, true, nullptr, std::move(manager));

  QVERIFY(!controller.modelReady());
  QVERIFY(controller.modelSetupRequired());
  QVERIFY(controller.shortcutAction()->isEnabled());
  controller.toggle();
  QVERIFY(!audioPtr->recording);
  QCOMPARE(controller.status(), QStringLiteral("Choose a speech model before starting dictation."));

  QTemporaryFile model;
  QVERIFY(model.open());
  QCOMPARE(model.write(QByteArray::fromHex("6c6d6767") + QByteArrayLiteral("test-model")), 14);
  model.flush();
  controller.setModelUrl(QUrl::fromLocalFile(model.fileName()));

  QTRY_VERIFY(controller.modelReady());
  QVERIFY(controller.shortcutAction()->isEnabled());
  controller.toggle();
  QVERIFY(audioPtr->recording);
}

void AppControllerTest::restrictsLanguageForLocalEnglishOnlyModel() {
  QTemporaryDir directory;
  auto network = std::make_unique<QNetworkAccessManager>();
  auto manager = std::make_unique<ModelManager>(
      QList<ModelCatalogEntry>{}, directory.filePath(QStringLiteral("managed")), network.get(),
      nullptr, [](const QString &) { return ModelManager::ModelValidationResult{true, true}; });
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false, true, nullptr, std::move(manager));
  controller.setLanguage(QStringLiteral("de"));
  QFile model(directory.filePath(QStringLiteral("custom.en.bin")));
  QVERIFY(model.open(QIODevice::WriteOnly));
  QCOMPARE(model.write(QByteArray::fromHex("6c6d6767") + QByteArrayLiteral("test-model")), 14);
  model.close();

  controller.setModelUrl(QUrl::fromLocalFile(model.fileName()));

  QTRY_VERIFY(controller.modelReady());
  QCOMPARE(controller.language(), QStringLiteral("en"));
  QCOMPARE(controller.availableLanguages().size(), 1);
}

void AppControllerTest::stopsRecordingWhenActiveModelDisappears() {
  QTemporaryDir directory;
  const QString modelPath = directory.filePath(QStringLiteral("custom.bin"));
  QFile model(modelPath);
  QVERIFY(model.open(QIODevice::WriteOnly));
  QCOMPARE(model.write(QByteArray::fromHex("6c6d6767") + QByteArrayLiteral("test-model")), 14);
  model.close();
  {
    KConfig config(QStringLiteral("kastwordrc"));
    KConfigGroup group(&config, QStringLiteral("General"));
    group.writeEntry("ModelPath", modelPath);
    group.sync();
  }
  auto network = std::make_unique<QNetworkAccessManager>();
  auto manager = std::make_unique<ModelManager>(
      QList<ModelCatalogEntry>{}, directory.filePath(QStringLiteral("managed")), network.get(),
      nullptr, [](const QString &) { return ModelManager::ModelValidationResult{true, false}; });
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false, true, nullptr, std::move(manager));
  QTRY_VERIFY(controller.modelReady());
  controller.toggle();
  QVERIFY(audioPtr->recording);

  QVERIFY(QFile::remove(modelPath));

  QTRY_VERIFY(!audioPtr->recording);
  QTRY_VERIFY(controller.isIdle());
  QVERIFY(!controller.modelReady());
}

void AppControllerTest::reportsModelVerificationAndReadiness() {
  QTemporaryDir directory;
  const QString modelPath = directory.filePath(QStringLiteral("custom.bin"));
  QFile model(modelPath);
  QVERIFY(model.open(QIODevice::WriteOnly));
  QCOMPARE(model.write(QByteArray::fromHex("6c6d6767") + QByteArrayLiteral("test-model")), 14);
  model.close();
  {
    KConfig config(QStringLiteral("kastwordrc"));
    KConfigGroup group(&config, QStringLiteral("General"));
    group.writeEntry("ModelPath", modelPath);
    group.sync();
  }
  QSemaphore validationGate;
  auto network = std::make_unique<QNetworkAccessManager>();
  auto manager = std::make_unique<ModelManager>(
      QList<ModelCatalogEntry>{}, directory.filePath(QStringLiteral("managed")), network.get(),
      nullptr, [&validationGate](const QString &) {
        validationGate.acquire();
        return ModelManager::ModelValidationResult{true, false};
      });
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      false, true, nullptr, std::move(manager));
  const auto releaseValidation = qScopeGuard([&validationGate] { validationGate.release(); });

  QCOMPARE(controller.status(), QStringLiteral("Verifying the speech model…"));
  QVERIFY(!controller.modelReady());
  validationGate.release();
  QTRY_VERIFY(controller.modelReady());
  QCOMPARE(controller.status(), QStringLiteral("Ready"));
}

void AppControllerTest::retriesRejectedShortcutMigration() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto desktop = std::make_unique<FakeDesktopIntegration>();
  auto *desktopPtr = desktop.get();
  desktop->currentShortcuts = {QKeySequence(QStringLiteral("Meta+Shift+D"))};
  desktop->shortcutChangeAccepted = false;

  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      true, false, nullptr, {}, std::move(desktop));

  QCOMPARE(desktopPtr->migratedShortcuts,
           QList<QKeySequence>{QKeySequence(QStringLiteral("Meta+Z"))});
  QCOMPARE(controller.shortcut(), QKeySequence(QStringLiteral("Meta+Shift+D")));
  KConfig config(QStringLiteral("kastwordrc"));
  const KConfigGroup group(&config, QStringLiteral("General"));
  QVERIFY(!group.readEntry("ShortcutMigratedToMetaZ", false));
}

void AppControllerTest::configuresDesktopIntegrationAndReportsFailures() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  auto output = std::make_unique<FakeTextOutput>();
  auto desktop = std::make_unique<FakeDesktopIntegration>();
  auto *desktopPtr = desktop.get();
  desktop->currentShortcuts = {QKeySequence(QStringLiteral("Meta+Z"))};
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      true, false, nullptr, {}, std::move(desktop));

  QCOMPARE(desktopPtr->configuredAction, controller.shortcutAction());
  QCOMPARE(desktopPtr->configuredShortcuts,
           QList<QKeySequence>{QKeySequence(QStringLiteral("Meta+Z"))});
  QCOMPARE(desktopPtr->cleanedComponent, QStringLiteral("Kastword"));

  controller.revealHistoryStorage();
  QCOMPARE(desktopPtr->revealedFile, controller.history()->property("storagePath").toString());
  controller.openModelStorage();
  QCOMPARE(desktopPtr->openedDirectory, controller.modelManager()->storagePath());

  QSignalSpy shortcutChanged(&controller, &AppController::shortcutChanged);
  desktopPtr->reportShortcutChange(QKeySequence(QStringLiteral("Meta+Shift+W")));
  QCOMPARE(controller.shortcut(), QKeySequence(QStringLiteral("Meta+Shift+W")));
  QCOMPARE(shortcutChanged.count(), 1);

  QVERIFY(controller.setShortcut(QKeySequence(QStringLiteral("Meta+Shift+X"))));
  QCOMPARE(controller.shortcut(), QKeySequence(QStringLiteral("Meta+Shift+X")));
  QCOMPARE(controller.shortcutText(), QStringLiteral("Meta+Shift+X"));
  QCOMPARE(desktopPtr->migratedShortcuts,
           QList<QKeySequence>{QKeySequence(QStringLiteral("Meta+Shift+X"))});
  QVERIFY(!desktopPtr->migratedWithAutoload);

  const QString statusBeforeShortcutFailure = controller.status();
  desktopPtr->shortcutChangeAccepted = false;
  QVERIFY(!controller.setShortcut(QKeySequence(QStringLiteral("Meta+Shift+Y"))));
  QCOMPARE(controller.shortcut(), QKeySequence(QStringLiteral("Meta+Shift+X")));
  QCOMPARE(controller.status(), statusBeforeShortcutFailure);

  desktopPtr->shortcutChangeAccepted = true;
  QVERIFY(controller.setShortcut(QKeySequence()));
  QCOMPARE(controller.shortcutText(), QStringLiteral("None"));

  controller.toggle();
  QVERIFY(controller.status().contains(QStringLiteral("Stop Dictation")));
  QCOMPARE(desktopPtr->notifications.size(), 1);
  QCOMPARE(desktopPtr->notifications.constLast().title, QStringLiteral("Dictation started"));
  QVERIFY(desktopPtr->notifications.constLast().text.contains(QStringLiteral("tray action")));
  QVERIFY(!desktopPtr->notifications.constLast().text.contains(QStringLiteral("None")));
  QVERIFY(desktopPtr->notifications.constLast().persistent);

  audioPtr->fail(QStringLiteral("Deterministic backend failure."));
  QCOMPARE(desktopPtr->closeCount, 2);
  QCOMPARE(desktopPtr->notifications.size(), 2);
  QCOMPARE(desktopPtr->notifications.constLast().kind, DesktopIntegration::NotificationKind::Error);
  QCOMPARE(desktopPtr->notifications.constLast().text,
           QStringLiteral("Deterministic backend failure."));

  audioPtr->setInputs({});
  QSignalSpy audioInputSetupRequested(&controller, &AppController::audioInputSetupRequested);
  controller.toggle();
  QCOMPARE(audioInputSetupRequested.count(), 1);
  QCOMPARE(desktopPtr->notifications.size(), 3);
  QCOMPARE(desktopPtr->notifications.constLast().kind, DesktopIntegration::NotificationKind::Error);
  QCOMPARE(desktopPtr->notifications.constLast().title, QStringLiteral("Microphone unavailable"));
  QCOMPARE(desktopPtr->notifications.constLast().text,
           QStringLiteral("No microphone is available."));

  controller.setAudioInputId(AudioCapture::noDeviceId());
  controller.toggle();
  QCOMPARE(audioInputSetupRequested.count(), 2);
  QCOMPARE(desktopPtr->notifications.size(), 4);
  QCOMPARE(desktopPtr->notifications.constLast().kind, DesktopIntegration::NotificationKind::Error);
  QCOMPARE(desktopPtr->notifications.constLast().title, QStringLiteral("Audio input disabled"));
  QCOMPARE(desktopPtr->notifications.constLast().text,
           QStringLiteral("No audio input is selected. Choose an input to enable dictation."));

  desktopPtr->fileOpenAccepted = false;
  controller.revealHistoryStorage();
  QCOMPARE(controller.status(),
           QStringLiteral("The history storage location could not be opened."));
  QCOMPARE(desktopPtr->notifications.constLast().kind, DesktopIntegration::NotificationKind::Error);
  controller.openModelStorage();
  QCOMPARE(controller.status(), QStringLiteral("The model storage folder could not be opened."));
  QCOMPARE(desktopPtr->notifications.constLast().text, controller.status());
}

void AppControllerTest::suppressesProgressNotificationsWhenDisabled() {
  auto audio = std::make_unique<FakeAudioCapture>();
  auto *audioPtr = audio.get();
  auto output = std::make_unique<FakeTextOutput>();
  auto desktop = std::make_unique<FakeDesktopIntegration>();
  auto *desktopPtr = desktop.get();
  desktop->currentShortcuts = {QKeySequence(QStringLiteral("Meta+Z"))};
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return qMakePair(QStringLiteral("hello world"), QString());
      },
      true, false, nullptr, {}, std::move(desktop));
  QVERIFY(controller.progressNotifications());
  QSignalSpy changed(&controller, &AppController::progressNotificationsChanged);

  controller.setProgressNotifications(false);
  controller.setProgressNotifications(false);
  QCOMPARE(changed.count(), 1);
  KConfig config(QStringLiteral("kastwordrc"));
  const KConfigGroup group(&config, QStringLiteral("General"));
  QVERIFY(!group.readEntry("ProgressNotifications", true));

  controller.toggle();
  QCOMPARE(controller.state(), AppController::State::Recording);
  controller.toggle();
  QTRY_COMPARE(controller.state(), AppController::State::Success);
  QVERIFY(desktopPtr->notifications.isEmpty());

  QTRY_COMPARE_WITH_TIMEOUT(controller.state(), AppController::State::Idle, 2000);
  controller.toggle();
  audioPtr->fail(QStringLiteral("Deterministic backend failure."));
  QCOMPARE(desktopPtr->notifications.size(), 1);
  QCOMPARE(desktopPtr->notifications.constLast().kind, DesktopIntegration::NotificationKind::Error);
}

void AppControllerTest::reportsAutomaticPasteFailuresToDesktop_data() {
  QTest::addColumn<QString>("status");
  QTest::newRow("failed to start")
      << QStringLiteral("Automatic paste helper could not be started.");
  QTest::newRow("crashed") << QStringLiteral("Automatic paste helper crashed.");
  QTest::newRow("process error") << QStringLiteral("Automatic paste helper encountered an error.");
  QTest::newRow("nonzero exit") << QStringLiteral(
      "Automatic paste helper failed with exit code 9.");
}

void AppControllerTest::reportsAutomaticPasteFailuresToDesktop() {
  QFETCH(QString, status);
  auto audio = std::make_unique<FakeAudioCapture>();
  auto output = std::make_unique<FakeTextOutput>();
  auto *outputPtr = output.get();
  auto desktop = std::make_unique<FakeDesktopIntegration>();
  auto *desktopPtr = desktop.get();
  AppController controller(
      std::move(audio), std::move(output),
      [](const QByteArray &, const QString &, const QString &) {
        return QPair<QString, QString>();
      },
      true, false, nullptr, {}, std::move(desktop));

  outputPtr->reportDeliveryFailure(status);

  QCOMPARE(controller.status(), status);
  QCOMPARE(desktopPtr->notifications.size(), 1);
  QCOMPARE(desktopPtr->notifications.constFirst().kind,
           DesktopIntegration::NotificationKind::Error);
  QCOMPARE(desktopPtr->notifications.constFirst().title, QStringLiteral("Automatic paste failed"));
  QCOMPARE(desktopPtr->notifications.constFirst().text, status);
}

void AppControllerTest::presentsTrayStates_data() {
  QTest::addColumn<int>("state");
  QTest::addColumn<bool>("actionEnabled");
  QTest::addColumn<QString>("icon");
  QTest::addColumn<QString>("text");
  QTest::addColumn<bool>("enabled");

  using State = AppController::State;
  QTest::newRow("idle ready") << int(State::Idle) << true
                              << QStringLiteral("audio-input-microphone")
                              << QStringLiteral("Start Dictation") << true;
  QTest::newRow("idle unavailable")
      << int(State::Idle) << false << QStringLiteral("audio-input-microphone")
      << QStringLiteral("Start Dictation") << false;
  QTest::newRow("recording") << int(State::Recording) << true << QStringLiteral("media-record")
                             << QStringLiteral("Stop and Transcribe") << true;
  QTest::newRow("transcribing") << int(State::Transcribing) << true
                                << QStringLiteral("view-refresh") << QStringLiteral("Transcribing…")
                                << false;
  QTest::newRow("success") << int(State::Success) << true << QStringLiteral("dialog-information")
                           << QStringLiteral("Start Dictation") << true;
}

void AppControllerTest::presentsTrayStates() {
  QFETCH(int, state);
  QFETCH(bool, actionEnabled);
  QFETCH(QString, icon);
  QFETCH(QString, text);
  QFETCH(bool, enabled);

  const TrayPresentation presentation = trayPresentation(state, actionEnabled);
  QCOMPARE(presentation.iconName, icon);
  QCOMPARE(presentation.actionText, text);
  QCOMPARE(presentation.actionEnabled, enabled);
}

void AppControllerTest::reportsInjectedAudioDiscoveryAndBackendErrors_data() {
  QTest::addColumn<QAudio::Error>("error");
  QTest::addColumn<QString>("message");
  QTest::newRow("open") << QAudio::OpenError
                        << QStringLiteral("The microphone could not be opened.");
  QTest::newRow("io") << QAudio::IOError << QStringLiteral("The microphone stopped responding.");
  QTest::newRow("fatal") << QAudio::FatalError << QStringLiteral("The microphone backend failed.");
  QTest::newRow("unknown") << QAudio::NoError
                           << QStringLiteral("Microphone capture stopped unexpectedly.");
}

void AppControllerTest::reportsInjectedAudioDiscoveryAndBackendErrors() {
  QFETCH(QAudio::Error, error);
  QFETCH(QString, message);
  QCOMPARE(AudioCapture::errorMessageFor(error), message);

  AudioCapture capture([] { return QAudioDevice(); });
  QString startError;
  QVERIFY(!capture.start(&startError));
  QCOMPARE(startError, QStringLiteral("No microphone is available."));

  AudioCapture invalidFormatCapture(QAudioFormat(), [](const QAudioDevice &, const QAudioFormat &) {
    return std::unique_ptr<AudioCaptureBackend>();
  });
  QVERIFY(!invalidFormatCapture.start(&startError));
  QCOMPARE(startError, QStringLiteral("The microphone reported an invalid audio format."));

  QAudioFormat format;
  format.setSampleRate(16000);
  format.setChannelCount(1);
  format.setSampleFormat(QAudioFormat::Int16);
  AudioCapture missingFactoryCapture(format, AudioCapture::BackendFactory());
  QVERIFY(!missingFactoryCapture.start(&startError));
  QCOMPARE(startError, QStringLiteral("Could not start microphone capture."));
  AudioCapture nullBackendCapture(format, [](const QAudioDevice &, const QAudioFormat &) {
    return std::unique_ptr<AudioCaptureBackend>();
  });
  QVERIFY(!nullBackendCapture.start(&startError));
  QCOMPARE(startError, QStringLiteral("Could not start microphone capture."));

  QBuffer input;
  FakeAudioBackend *backend = nullptr;
  AudioCapture backendCapture(format,
                              [&backend, &input](const QAudioDevice &, const QAudioFormat &) {
                                auto created = std::make_unique<FakeAudioBackend>(&input);
                                backend = created.get();
                                return created;
                              });
  QSignalSpy failure(&backendCapture, &AudioCapture::captureFailed);
  QVERIFY(backendCapture.start(&startError));
  backend->fail(error);
  if (error == QAudio::NoError) {
    QCoreApplication::processEvents();
    QCOMPARE(failure.count(), 0);
    QVERIFY(backendCapture.isRecording());
  } else {
    QTRY_COMPARE(failure.count(), 1);
    QCOMPARE(failure.constFirst().constFirst().toString(), message);
    QVERIFY(!backendCapture.isRecording());
  }
}

void AppControllerTest::ignoresStaleAudioInputSignals() {
  QAudioFormat format;
  format.setSampleRate(16000);
  format.setChannelCount(1);
  format.setSampleFormat(QAudioFormat::Int16);
  QBuffer monitoringInput;
  QBuffer recordingInput;
  QVERIFY(monitoringInput.open(QIODevice::ReadWrite));
  QVERIFY(recordingInput.open(QIODevice::ReadWrite));
  const qint16 sample = 16000;
  monitoringInput.write(reinterpret_cast<const char *>(&sample), sizeof(sample));
  recordingInput.write(reinterpret_cast<const char *>(&sample), sizeof(sample));
  monitoringInput.seek(0);
  recordingInput.seek(0);
  int backendCount = 0;
  AudioCapture capture(format, [&backendCount, &monitoringInput,
                                &recordingInput](const QAudioDevice &, const QAudioFormat &) {
    QIODevice *input = backendCount++ == 0 ? static_cast<QIODevice *>(&monitoringInput)
                                           : static_cast<QIODevice *>(&recordingInput);
    return std::make_unique<FakeAudioBackend>(input);
  });

  capture.setMonitoringEnabled(true);
  QCOMPARE(backendCount, 1);
  QString error;
  QVERIFY(capture.start(&error));
  QCOMPARE(backendCount, 2);

  QSignalSpy levelChanged(&capture, &AudioCapture::levelChanged);
  QVERIFY(QMetaObject::invokeMethod(&monitoringInput, "readyRead"));
  QCOMPARE(levelChanged.count(), 0);
  QCOMPARE(monitoringInput.pos(), 0);

  QVERIFY(QMetaObject::invokeMethod(&recordingInput, "readyRead"));
  QCOMPARE(levelChanged.count(), 1);
  QVERIFY(levelChanged.constFirst().constFirst().toReal() > 0.0);
  capture.setMonitoringEnabled(false);
  capture.stop();
}

void AppControllerTest::pausesMonitoringWhileRecording() {
  QAudioFormat format;
  format.setSampleRate(16000);
  format.setChannelCount(1);
  format.setSampleFormat(QAudioFormat::Int16);
  QBuffer input;
  QVERIFY(input.open(QIODevice::ReadWrite));
  const qint16 sample = 16000;
  input.write(reinterpret_cast<const char *>(&sample), sizeof(sample));
  input.seek(0);
  int backendCount = 0;
  FakeAudioBackend *backend = nullptr;
  AudioCapture capture(
      format, [&backendCount, &backend, &input](const QAudioDevice &, const QAudioFormat &) {
        ++backendCount;
        auto created = std::make_unique<FakeAudioBackend>(&input);
        backend = created.get();
        return created;
      });

  capture.setMonitoringEnabled(true);
  QVERIFY(capture.monitoringRequested());
  QVERIFY(!capture.isRecording());
  QCOMPARE(backendCount, 1);
  QSignalSpy levelChanged(&capture, &AudioCapture::levelChanged);
  QVERIFY(QMetaObject::invokeMethod(&input, "readyRead"));
  QCOMPARE(levelChanged.count(), 1);
  QVERIFY(levelChanged.constFirst().constFirst().toReal() > 0.0);

  QString error;
  QVERIFY(capture.start(&error));
  QVERIFY(capture.isRecording());
  QCOMPARE(backendCount, 2);

  capture.stop();
  QVERIFY(!capture.isRecording());
  QVERIFY(capture.monitoringRequested());
  QCOMPARE(backendCount, 3);

  backend->fail(QAudio::FatalError);
  QTRY_VERIFY(!capture.monitoringError().isEmpty());
  QVERIFY(capture.monitoringRequested());
  QVERIFY(!capture.isRecording());
  capture.retryMonitoring();
  QCOMPARE(backendCount, 4);
  QVERIFY(capture.monitoringError().isEmpty());

  capture.setSelectedDeviceId(AudioCapture::noDeviceId());
  QVERIFY(!capture.selectedDeviceAvailable());
  QVERIFY(!capture.isRecording());
  QVERIFY(capture.monitoringRequested());
  QCOMPARE(backendCount, 4);

  capture.setMonitoringEnabled(false);
  QVERIFY(!capture.monitoringRequested());
}

void AppControllerTest::activatesAndTogglesApplicationWindow() {
  bool visible = false;
  int showCount = 0;
  int hideCount = 0;
  int raiseCount = 0;
  int requestCount = 0;
  const WindowActivation window = {
      [&visible] { return visible; },
      [&visible, &hideCount] {
        visible = false;
        ++hideCount;
      },
      [&visible, &showCount] {
        visible = true;
        ++showCount;
      },
      [&raiseCount] { ++raiseCount; },
      [&requestCount] { ++requestCount; },
  };

  activateWindow(window, false);
  QVERIFY(visible);
  QCOMPARE(showCount, 1);
  QCOMPARE(raiseCount, 1);
  QCOMPARE(requestCount, 1);

  activateWindow(window, true);
  QVERIFY(!visible);
  QCOMPARE(hideCount, 1);

  activateWindow(window, true);
  QVERIFY(visible);
  QCOMPARE(showCount, 2);
  QCOMPARE(raiseCount, 2);
  QCOMPARE(requestCount, 2);
}

QTEST_MAIN(AppControllerTest)
#include "AppControllerTest.moc"
