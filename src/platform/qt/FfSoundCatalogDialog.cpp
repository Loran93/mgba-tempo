/* ff-bgm1x: 소리 분류 창. 설명은 FfSoundCatalogDialog.h */
#include "FfSoundCatalogDialog.h"

#include <iterator>
#include <QCoreApplication>
#include <QFile>

#include <QComboBox>
#include <QDateTime>
#include <QEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "BgmReplacer.h"
#include "sound_catalog.h"

using namespace QGBA;

FfSoundCatalogDialog* FfSoundCatalogDialog::s_current = nullptr;

namespace {

const int kKinds[] = {SoundCatalog::Kind_Auto, SoundCatalog::Kind_Bgm, SoundCatalog::Kind_Jingle,
                      SoundCatalog::Kind_Cutscene, SoundCatalog::Kind_Sfx, SoundCatalog::Kind_None};

QString typeName(int type) {
	switch (type) {
	case SoundCatalog::Type_Song:
		return QCoreApplication::translate("Tempo", "Track");
	case SoundCatalog::Type_Cry:
		return QCoreApplication::translate("Tempo", "Cry");
	case SoundCatalog::Type_Sfx:
		return QCoreApplication::translate("Tempo", "Sound effect");
	}
	return QCoreApplication::translate("Tempo", "Other");
}

QString kindLabel(int kind) {
	switch (kind) {
	case SoundCatalog::Kind_Unknown: return QCoreApplication::translate("Tempo", "Not yet heard");
	case SoundCatalog::Kind_Auto: return QCoreApplication::translate("Tempo", "Automatic (default)");
	case SoundCatalog::Kind_None: return QCoreApplication::translate("Tempo", "Original audio");
	case SoundCatalog::Kind_Bgm: return QCoreApplication::translate("Tempo", "Music");
	case SoundCatalog::Kind_Jingle: return QCoreApplication::translate("Tempo", "Jingle or dialogue");
	case SoundCatalog::Kind_Cutscene: return QCoreApplication::translate("Tempo", "Cutscene");
	case SoundCatalog::Kind_Sfx: return QCoreApplication::translate("Tempo", "Sound effect");
	}
	return QStringLiteral("?");
}

// The shared catalog stores generated names in Korean, including old imports.
// Translate those defaults for display only. User labels are kept verbatim.
QString soundName(const std::string& value) {
	const QString name = QString::fromStdString(value);
	if (name.startsWith(QStringLiteral("울음소리 전체"))) {
		return QCoreApplication::translate("Tempo", "All cries");
	}
	if (name.startsWith(QStringLiteral("곡 "))) {
		return QCoreApplication::translate("Tempo", "Track") + name.mid(1);
	}
	if (name.startsWith(QStringLiteral("효과음 "))) {
		return QCoreApplication::translate("Tempo", "Sound effect") + name.mid(3);
	}
	return name;
}

enum Column { Col_Order, Col_Type, Col_Name, Col_Auto, Col_User, Col_Volume, Col_Count, Col_Key, Col_Num };

}

void FfSoundCatalogDialog::open(QWidget* parent, Hooks hooks) {
	if (s_current) {
		s_current->show();
		s_current->raise();
		s_current->activateWindow();
		return;
	}
	s_current = new FfSoundCatalogDialog(parent, std::move(hooks));
	s_current->show();
}

void FfSoundCatalogDialog::closeIfOpen() {
	if (!s_current) {
		return;
	}
	FfSoundCatalogDialog* dlg = s_current;
	dlg->close();
	s_current = nullptr;
	delete dlg;
}

FfSoundCatalogDialog::~FfSoundCatalogDialog() {
	if (s_current == this) {
		s_current = nullptr;
	}
}

SoundCatalog* FfSoundCatalogDialog::catalog() {
	BgmReplacer* bgm = m_hooks.bgm ? m_hooks.bgm() : nullptr;
	SoundCatalog* cat = bgm ? &bgm->catalog() : nullptr;
	if (cat != m_shownCatalog) {
		// 게임이 바뀌었다: 새 게임에서 수집을 켜고, 재생 중인 소리는 멈춘다
		m_preview.stop();
		m_shownCatalog = cat;
		m_shownVersion = ~0u;
	}
	// 새 게임(같은 주소에 다시 만들어진 경우 포함)도 창이 열려 있는 동안은 수집한다
	if (cat && !m_closing && !cat->Collecting()) {
		cat->SetCollecting(true);
	}
	return cat;
}

FfSoundCatalogDialog::FfSoundCatalogDialog(QWidget* parent, Hooks hooks)
	: QDialog(parent)
	, m_hooks(std::move(hooks))
{
	setAttribute(Qt::WA_DeleteOnClose);
	setWindowTitle(QCoreApplication::translate("Tempo", "Sound catalog"));
	resize(1060, 520);

	QVBoxLayout* layout = new QVBoxLayout(this);
	m_status = new QLabel(this);
	m_status->setWordWrap(true);
	layout->addWidget(m_status);

	m_table = new QTableWidget(0, Col_Num, this);
	m_table->setHorizontalHeaderLabels({QCoreApplication::translate("Tempo", "Order"), QCoreApplication::translate("Tempo", "Type"), QCoreApplication::translate("Tempo", "Name"),
	                                    QCoreApplication::translate("Tempo", "Detected"), QCoreApplication::translate("Tempo", "Override"), QCoreApplication::translate("Tempo", "Volume"),
	                                    QCoreApplication::translate("Tempo", "Plays"), QCoreApplication::translate("Tempo", "ID")});
	m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
	m_table->setSelectionMode(QAbstractItemView::SingleSelection);
	m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
	m_table->verticalHeader()->setVisible(false);
	// 칸 너비는 모두 손으로 조절한다. 남는 자리는 마지막 칸(이름표)이 채운다
	m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
	m_table->horizontalHeader()->setStretchLastSection(true);
	m_table->setSortingEnabled(true);
	m_table->resizeColumnsToContents();
	for (int col = 0; col < Col_Num; ++col) {
		const QString title = m_table->horizontalHeaderItem(col)->text();
		m_table->setColumnWidth(col, m_table->fontMetrics().boundingRect(title).width() + 38);
	}
	for (int type : {SoundCatalog::Type_Song, SoundCatalog::Type_Cry, SoundCatalog::Type_Sfx}) {
		const int width = m_table->fontMetrics().boundingRect(typeName(type)).width() + 16;
		m_table->setColumnWidth(Col_Type, qMax(width, m_table->columnWidth(Col_Type)));
	}
	m_table->setColumnWidth(Col_Name, 200);
	for (int col : {Col_Auto, Col_User}) {
		for (int kind : kKinds) {
			const int width = m_table->fontMetrics().boundingRect(kindLabel(kind)).width() + 28;
			m_table->setColumnWidth(col, qMax(width, m_table->columnWidth(col)));
		}
	}
	layout->addWidget(m_table, 1);

	m_playing = new QLabel(this);
	layout->addWidget(m_playing);

	QHBoxLayout* row = new QHBoxLayout();
	m_playButton = new QPushButton(QCoreApplication::translate("Tempo", "Play"), this);
	QPushButton* stopButton = new QPushButton(QCoreApplication::translate("Tempo", "Stop"), this);
	m_kindBox = new QComboBox(this);
	for (int k : kKinds) {
		m_kindBox->addItem(kindLabel(k));
	}
	m_volumeBox = new QSpinBox(this);
	m_volumeBox->setRange(0, SoundCatalog::kMaxVolume);
	m_volumeBox->setSuffix(QString::fromUtf8(" %"));
	m_volumeBox->setValue(100);
	m_volumeBox->setToolTip(QCoreApplication::translate("Tempo", "100% is the original volume. Maximum 200%."));
	QPushButton* resetButton = new QPushButton(QCoreApplication::translate("Tempo", "Reset"), this);
	row->addWidget(m_playButton);
	row->addWidget(stopButton);
	row->addSpacing(16);
	row->addWidget(new QLabel(QCoreApplication::translate("Tempo", "Category"), this));
	row->addWidget(m_kindBox);
	row->addWidget(new QLabel(QCoreApplication::translate("Tempo", "Volume"), this));
	row->addWidget(m_volumeBox);
	row->addWidget(resetButton);
	row->addStretch(1);
	layout->addLayout(row);

	QHBoxLayout* row2 = new QHBoxLayout();
	QPushButton* importButton = new QPushButton(QCoreApplication::translate("Tempo", "Import…"), this);
	QPushButton* exportButton = new QPushButton(QCoreApplication::translate("Tempo", "Export…"), this);
	QPushButton* clearButton = new QPushButton(QCoreApplication::translate("Tempo", "Clear list"), this);
	row2->addWidget(importButton);
	row2->addWidget(exportButton);
	row2->addStretch(1);
	row2->addWidget(clearButton);
	layout->addLayout(row2);

	connect(m_playButton, &QPushButton::clicked, this, [this]() {
		const QString key = selectedKey();
		const qint64 now = QDateTime::currentMSecsSinceEpoch();
		if (m_preview.isPlaying() && !m_preview.isPaused()) {
			m_preview.setPaused(true);
			m_playElapsed += (now - m_playStartMs) / 1000.0;
			updatePlayButton();
			return;
		}
		if (m_preview.isPaused() && (key.isEmpty() || key == m_playingKey)) {
			m_preview.setPaused(false);
			m_playStartMs = now;
			updatePlayButton();
			return;
		}
		if (key.isEmpty()) {
			return;
		}
		BgmReplacer* bgm = m_hooks.bgm ? m_hooks.bgm() : nullptr;
		std::string err;
		if (bgm && bgm->gbDriver()) {
			int cryId = -1, cryPitch = 0, cryLength = 0;
			bgm->gbDriver()->lastCry(cryId, cryPitch, cryLength);
			if (m_preview.playGb(bgm->gbDriver()->rom(), bgm->gbDriver()->profile().tables, key.toStdString(), err,
			                     cryId, cryPitch, cryLength)) {
				err.clear();
			}
		} else if (!bgm || !bgm->isGba()) {
			err = QCoreApplication::translate("Tempo", "Start a game to preview sounds.").toStdString();
		} else if (m_preview.play(bgm->rom(), bgm->liveMirror(), key.toStdString(), err)) {
			err.clear();
		}
		if (!err.empty()) {
			QMessageBox::warning(this, windowTitle(), QString::fromStdString(err));
			return;
		}
		const int r = m_table->currentRow();
		m_playingName = m_table->item(r, Col_Name) ? m_table->item(r, Col_Name)->text() : key;
		m_playingKey = key;
		m_playStartMs = now;
		m_playElapsed = 0;
		m_playLength = m_preview.lengthSeconds();
		updatePlayButton();
	});
	connect(stopButton, &QPushButton::clicked, this, [this]() {
		m_preview.stop();
		updatePlayButton();
	});
	connect(m_table, &QTableWidget::cellDoubleClicked, this, [this](int r, int col) {
		m_table->selectRow(r);
		const QString key = selectedKey();
		SoundCatalog* cat = catalog();
		if (key.isEmpty() || !cat) {
			return;
		}
		if (col == Col_User) {
			QMenu menu(this);
			const int now = cat->UserKind(key.toStdString());
			for (int k : kKinds) {
				QAction* a = menu.addAction(kindLabel(k));
				a->setCheckable(true);
				a->setChecked(k == now);
				a->setData(k);
			}
			const QRect rect = m_table->visualItemRect(m_table->item(r, col));
			QAction* chosen = menu.exec(m_table->viewport()->mapToGlobal(rect.bottomLeft()));
			if (chosen) {
				applyKind(chosen->data().toInt());
			}
			return;
		}
		if (col == Col_Name) {
			// 이름 바꾸기 (GBA 곡은 롬에 이름이 없다). 비우면 원래 이름으로 돌아간다
			QLineEdit* edit = new QLineEdit(m_table);
			const QString label = QString::fromStdString(cat->Label(key.toStdString()));
			edit->setText(label.isEmpty() ? m_table->item(r, col)->text() : label);
			edit->setPlaceholderText(QCoreApplication::translate("Tempo", "Leave blank to restore the original name."));
			m_editing = true;
			m_table->setCellWidget(r, col, edit);
			edit->setFocus();
			edit->selectAll();
			const QString before = edit->text();
			connect(edit, &QLineEdit::editingFinished, this, [this, edit, key, r, col, before, label]() {
				if (!m_editing) {
					return;
				}
				m_editing = false;
				const QString text = edit->text().trimmed();
				// 아무것도 안 바꾸고 나가면 그대로 둔다
				if (text != before || (text.isEmpty() && !label.isEmpty())) {
					if (SoundCatalog* c = catalog()) {
						c->SetLabel(key.toStdString(), text.toStdString());
					}
				}
				m_table->removeCellWidget(r, col);
				refresh(true);
			});
			return;
		}
		if (col == Col_Volume) {
			QSpinBox* box = new QSpinBox(m_table);
			box->setRange(0, SoundCatalog::kMaxVolume);
			box->setSuffix(QString::fromUtf8(" %"));
			box->setValue(cat->Volume(key.toStdString()));
			m_editing = true;
			m_table->setCellWidget(r, col, box);
			box->setFocus();
			box->selectAll();
			connect(box, &QSpinBox::editingFinished, this, [this, box, key, r, col]() {
				if (!m_editing) {
					return;
				}
				m_editing = false;
				if (SoundCatalog* c = catalog()) {
					c->SetVolume(key.toStdString(), box->value());
				}
				m_table->removeCellWidget(r, col);
				refresh(true);
			});
			return;
		}
		m_playButton->click();
	});
	connect(m_kindBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int i) {
		if (m_updatingUi || i < 0) {
			return;
		}
		applyKind(kKinds[i]);
	});
	connect(m_volumeBox, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int v) {
		if (m_updatingUi) {
			return;
		}
		const QString key = selectedKey();
		SoundCatalog* cat = catalog();
		if (key.isEmpty() || !cat) {
			return;
		}
		cat->SetVolume(key.toStdString(), v);
		refresh(true);
	});
	connect(resetButton, &QPushButton::clicked, this, [this]() {
		const QString key = selectedKey();
		SoundCatalog* cat = catalog();
		if (key.isEmpty() || !cat) {
			return;
		}
		cat->ResetUser(key.toStdString());
		refresh(true);
		m_updatingUi = true;
		m_kindBox->setCurrentIndex(0);
		m_volumeBox->setValue(100);
		m_updatingUi = false;
	});
	connect(m_table, &QTableWidget::itemSelectionChanged, this, [this]() {
		const QString key = selectedKey();
		SoundCatalog* cat = catalog();
		const int user = key.isEmpty() || !cat ? SoundCatalog::Kind_Auto : cat->UserKind(key.toStdString());
		m_updatingUi = true;
		for (int i = 0; i < (int) (sizeof(kKinds) / sizeof(kKinds[0])); i++) {
			if (kKinds[i] == user) {
				m_kindBox->setCurrentIndex(i);
			}
		}
		m_volumeBox->setValue(key.isEmpty() || !cat ? 100 : cat->Volume(key.toStdString()));
		m_updatingUi = false;
	});
	connect(importButton, &QPushButton::clicked, this, [this]() {
		SoundCatalog* cat = catalog();
		if (!cat) {
			return;
		}
		const QString path = QFileDialog::getOpenFileName(this, QCoreApplication::translate("Tempo", "Import…"), QString(),
		                                                  QCoreApplication::translate("Tempo", "Sound catalog") + QStringLiteral(" (*.txt);;") + QCoreApplication::translate("Tempo", "All files") + QStringLiteral(" (*)"));
		if (path.isEmpty()) {
			return;
		}
		QFile file(path);
		if (!file.open(QIODevice::ReadOnly)) {
			QMessageBox::warning(this, windowTitle(), QCoreApplication::translate("Tempo", "Cannot open the file."));
			return;
		}
		const auto data = file.readAll();
		if (file.error() != QFileDevice::NoError) {
			QMessageBox::warning(this, windowTitle(), file.errorString());
			return;
		}
		std::string err;
		if (!cat->ImportText(data.toStdString(), err)) {
			QMessageBox::warning(this, windowTitle(), QCoreApplication::translate("Tempo", "This catalog belongs to another game."));
		}
		refresh(true);
	});
	connect(exportButton, &QPushButton::clicked, this, [this]() {
		SoundCatalog* cat = catalog();
		if (!cat) {
			return;
		}
		const std::string code = cat->GameCode();
		const QString name = QString::fromStdString(code.empty() ? std::string("sounds") : code) + QString::fromUtf8(".txt");
		const QString path = QFileDialog::getSaveFileName(this, QCoreApplication::translate("Tempo", "Export…"), name,
		                                                  QCoreApplication::translate("Tempo", "Sound catalog") + QStringLiteral(" (*.txt)"));
		if (path.isEmpty()) {
			return;
		}
		if (!cat->ExportTo(path.toStdString())) {
			QMessageBox::warning(this, windowTitle(), QCoreApplication::translate("Tempo", "Cannot write the file."));
		}
	});
	connect(clearButton, &QPushButton::clicked, this, [this]() {
		if (SoundCatalog* cat = catalog()) {
			cat->ClearSeen();
		}
		refresh(true);
	});

	m_timer = new QTimer(this);
	connect(m_timer, &QTimer::timeout, this, [this]() {
		refresh(false);
		updateMode();
		updatePlayButton();
		if (m_preview.isPlaying()) {
			const bool paused = m_preview.isPaused();
			const double sec = m_playElapsed + (paused ? 0 : (QDateTime::currentMSecsSinceEpoch() - m_playStartMs) / 1000.0);
			QString t = (paused ? (QCoreApplication::translate("Tempo", "Paused") + QStringLiteral(" — %1 — %2 s")) : (QCoreApplication::translate("Tempo", "Playing") + QStringLiteral(" — %1 — %2 s")))
			                .arg(m_playingName)
			                .arg(sec, 0, 'f', 1);
			if (m_playLength > 0) {
				t += QStringLiteral(" / ≈ %1 s").arg(m_playLength, 0, 'f', 1);
			}
			m_playing->setText(t);
		} else {
			m_playing->setText(m_playingName.isEmpty() ? QString() : (QCoreApplication::translate("Tempo", "Finished") + QStringLiteral(" — %1")).arg(m_playingName));
		}
	});
	m_timer->start(300);

	catalog();
	refresh(true);
	updateMode();
}

void FfSoundCatalogDialog::updatePlayButton() {
	const QString text = m_preview.isPlaying() && !m_preview.isPaused() ? QCoreApplication::translate("Tempo", "Pause") : QCoreApplication::translate("Tempo", "Play");
	if (m_playButton->text() != text) {
		m_playButton->setText(text);
	}
}

QString FfSoundCatalogDialog::selectedKey() const {
	const int r = m_table->currentRow();
	if (r < 0) {
		return {};
	}
	QTableWidgetItem* it = m_table->item(r, Col_Key);
	return it ? it->text() : QString();
}

void FfSoundCatalogDialog::applyKind(int kind) {
	const QString key = selectedKey();
	SoundCatalog* cat = catalog();
	if (key.isEmpty() || !cat) {
		return;
	}
	cat->SetUserKind(key.toStdString(), kind);
	refresh(true);
}

void FfSoundCatalogDialog::refresh(bool force) {
	if (m_editing) {
		return;
	}
	SoundCatalog* cat = catalog();
	const unsigned v = cat ? cat->SeenVersion() : 0;
	if (!force && v == m_shownVersion) {
		return;
	}
	m_shownVersion = v;
	const QString keep = selectedKey();
	const std::vector<SoundCatalog::Seen> list = cat ? cat->SeenList() : std::vector<SoundCatalog::Seen>();
	m_table->setSortingEnabled(false);
	m_table->setRowCount((int) list.size());
	for (int r = 0; r < (int) list.size(); r++) {
		const SoundCatalog::Seen& s = list[r];
		auto item = [&](int col) {
			QTableWidgetItem* it = m_table->item(r, col);
			if (!it) {
				it = new QTableWidgetItem();
				m_table->setItem(r, col, it);
			}
			return it;
		};
		item(Col_Order)->setData(Qt::DisplayRole, (int) s.order + 1);
		item(Col_Type)->setText(typeName(s.type));
		// 사용자가 붙인 이름이 있으면 그것을, 원래 이름은 풍선 도움말로
		item(Col_Name)->setText(s.label.empty() ? soundName(s.name) : QString::fromStdString(s.label));
		item(Col_Name)->setToolTip(s.label.empty() ? QCoreApplication::translate("Tempo", "Double-click to rename.")
		                                           : (QCoreApplication::translate("Tempo", "Original name") + QStringLiteral(" — %1")).arg(soundName(s.name)));
		item(Col_Auto)->setText(kindLabel(s.auto_kind));
		item(Col_User)->setText(s.user_kind == SoundCatalog::Kind_Auto ? QString::fromUtf8("-") : kindLabel(s.user_kind));
		item(Col_Volume)->setText(QString::fromUtf8("%1 %").arg(s.volume));
		item(Col_Count)->setData(Qt::DisplayRole, s.count);
		item(Col_Key)->setText(QString::fromStdString(s.key));
	}
	m_table->setSortingEnabled(true);
	if (!keep.isEmpty()) {
		for (int r = 0; r < m_table->rowCount(); r++) {
			if (m_table->item(r, Col_Key) && m_table->item(r, Col_Key)->text() == keep) {
				m_table->selectRow(r);
			}
		}
	}
}

void FfSoundCatalogDialog::updateMode() {
	SoundCatalog* cat = catalog();
	BgmReplacer* bgm = m_hooks.bgm ? m_hooks.bgm() : nullptr;
	QString game;
	if (!cat || cat->GameCode().empty() || !bgm || (!bgm->isGba() && !bgm->gbDriver())) {
		m_status->setText(QCoreApplication::translate("Tempo", "No game or unsupported audio."));
		return;
	} else {
		game = QString::fromStdString(cat->GameTitle() + " [" + cat->GameCode() + "]");
	}
	QString text;
	if (isActiveWindow()) {
		text = game + QStringLiteral(" — ") + QCoreApplication::translate("Tempo", "Paused. Return to the game window to collect sounds. Changes are saved here") + QStringLiteral("\n") +
		       QString::fromStdString(cat->StoragePath());
	} else {
		text = game + QStringLiteral(" — ") + QCoreApplication::translate("Tempo", "Collecting sounds. Select this window to pause the game.");
	}
	if (m_status->text() != text) {
		m_status->setText(text);
	}
}

void FfSoundCatalogDialog::pauseGame() {
	if (m_pausedByUs || !m_hooks.isRunning || !m_hooks.isRunning()) {
		return;
	}
	m_hooks.pause();
	m_pausedByUs = true;
}

void FfSoundCatalogDialog::resumeGame() {
	if (!m_pausedByUs) {
		return;
	}
	m_pausedByUs = false;
	if (m_hooks.resume) {
		m_hooks.resume();
	}
}

void FfSoundCatalogDialog::changeEvent(QEvent* event) {
	QDialog::changeEvent(event);
	if (event->type() != QEvent::ActivationChange || m_closing || !isVisible()) {
		return;
	}
	if (isActiveWindow()) {
		pauseGame();
	} else if (m_pausedByUs) {
		m_preview.stop();
		resumeGame();
	}
	updateMode();
}

void FfSoundCatalogDialog::hideEvent(QHideEvent* event) {
	m_closing = true;
	m_preview.stop();
	// 지금 게임의 것으로 다시 구한다 (게임을 닫았으면 예전 포인터는 쓰면 안 된다)
	if (SoundCatalog* cat = catalog()) {
		cat->SetCollecting(false);
	}
	resumeGame();
	QDialog::hideEvent(event);
	deleteLater();
}
