// SPDX-License-Identifier: MPL-2.0
#include "TasMovie.h"
#include <QCryptographicHash>
#include <QDataStream>
#include <QFile>
#include <QSaveFile>
#include <QtEndian>
#ifdef M_CORE_GBA
#include <mgba/internal/gba/gba.h>
#include <mgba-util/vfs.h>
#include <cstdlib>

using namespace QGBA;

static QByteArray digest(const QByteArray& data) {
	return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

QByteArray TasMovie::fingerprint(mCore* c) {
	auto& v = static_cast<GBA*>(c->board)->video;
	QCryptographicHash h(QCryptographicHash::Sha256);
	h.addData(reinterpret_cast<const char*>(v.vram), SIZE_VRAM);
	h.addData(reinterpret_cast<const char*>(v.palette), SIZE_PALETTE_RAM);
	h.addData(reinterpret_cast<const char*>(v.oam.raw), SIZE_OAM);
	return h.result();
}

bool TasMovie::write() {
	QByteArray data("FFTAS001", 8);
	QDataStream out(&data, QIODevice::Append);
	out.setByteOrder(QDataStream::LittleEndian);
	out << crc << quint32(frame) << quint32(state.size()) << quint32(save.size()) << epoch;
	data += state;
	data += save;
	data += inputs;
	data += checks;
	data += digest(data);
	QSaveFile f(path);
	return f.open(QIODevice::WriteOnly) && f.write(data) == data.size() && f.commit();
}

QString TasMovie::read(mCore* c) {
	QFile f(path);
	if (!f.open(QIODevice::ReadOnly)) return f.errorString();
	const QString invalid = QStringLiteral("File FFTAS danneggiato o incompatibile.");
	if (f.size() < 64 || f.size() > 2 * 1024 * 1024) return invalid;
	QByteArray data = f.read(2 * 1024 * 1024);
	if (!data.startsWith("FFTAS001") || digest(data.left(data.size()-32)) != data.right(32)) return invalid;
	QDataStream in(data.mid(8, 24));
	in.setByteOrder(QDataStream::LittleEndian);
	quint32 game, count, bytes, sram;
	in >> game >> count >> bytes >> sram >> epoch;
	if (in.status() != QDataStream::Ok || !count || count > Limit ||
	    bytes != c->stateSize(c) || sram > 131072 || epoch < -1000000000000LL ||
	    epoch > 10000000000000LL) return invalid;
	if (game != crc) return QStringLiteral("ROM diversa. Apri la stessa versione usata per la registrazione.");
	const int hashes = ((count + Interval - 1) / Interval) * 32;
	if (data.size() != int(64 + bytes + sram + 2 * count + hashes)) return invalid;
	state = data.mid(32, bytes);
	save = data.mid(32 + bytes, sram);
	inputs = data.mid(32 + bytes + sram, 2 * count);
	checks = data.mid(32 + bytes + sram + 2 * count, hashes);
	total = count;
	return {};
}

QString TasMovie::start(mCore* c, const QString& file, Mode requested) {
	if (mode != Idle) return QStringLiteral("Ferma prima la TAS attiva.");
	if (c->platform(c) != mPLATFORM_GBA) return QStringLiteral("TAS disponibile solo per GBA.");
	if (requested == Record) {
		QSaveFile probe(file);
		if (!probe.open(QIODevice::WriteOnly)) return probe.errorString();
		probe.cancelWriting();
	}
	path = file;
	frame = total = mismatch = 0;
	c->checksum(c, &crc, mCHECKSUM_CRC32);
	rtcType = c->rtc.override;
	rtcValue = c->rtc.value;
	auto& s = static_cast<GBA*>(c->board)->memory.savedata;
	if (requested == Record) {
		state = QByteArray(int(c->stateSize(c)), 0);
		if (!c->saveState(c, state.data())) return QStringLiteral("Impossibile acquisire lo stato iniziale.");
		void* memory = nullptr;
		size_t n = c->savedataClone(c, &memory);
		if (n > 131072 || n != GBASavedataSize(&s) || (n && !memory)) {
			free(memory);
			return QStringLiteral("Impossibile copiare il salvataggio.");
		}
		save = QByteArray(static_cast<const char*>(memory), int(n));
		free(memory);
		inputs.clear();
		checks.clear();
		epoch = qint64(c->rtc.d.unixTime(&c->rtc.d)) * 1000 -
		        qint64(c->frameCounter(c)) * c->frameCycles(c) * 1000 / c->frequency(c);
	} else {
		QString error = read(c);
		if (!error.isEmpty()) return error;
		backup = QByteArray(int(c->stateSize(c)), 0);
		if (!c->saveState(c, backup.data())) return QStringLiteral("Backup della partita non riuscito.");
		oldKeys = c->getKeys(c);
		// Keep the real mapping and its dirty flags intact. Even automatic
		// writes and changes of save type during replay use a memory file.
		VFile* temp = VFileMemChunk(save.constData(), save.size());
		if (!temp) return QStringLiteral("Memoria insufficiente.");
		original = s;
		s = {};
		s.timing = original.timing;
		s.gpio = original.gpio;
		GBASavedataInit(&s, temp);
		if (!c->loadState(c, state.constData())) {
			restore(c);
			return QStringLiteral("Stato iniziale incompatibile.");
		}
		c->setKeys(c, keys());
	}
	c->rtc.override = RTC_FAKE_EPOCH;
	c->rtc.value = epoch;
	mode = requested;
	return {};
}

void TasMovie::restore(mCore* c) {
	auto& s = static_cast<GBA*>(c->board)->memory.savedata;
	VFile* temp = s.realVf;
	GBASavedataDeinit(&s);
	if (temp) temp->close(temp);
	s = original;
	original = {};
	c->loadState(c, backup.constData());
	c->setKeys(c, oldKeys);
	backup.clear();
}

uint16_t TasMovie::keys() const {
	return qFromLittleEndian<quint16>(reinterpret_cast<const uchar*>(inputs.constData() + 2 * frame)) & 0x3FF;
}

bool TasMovie::advance(mCore* c) {
	if (mode == Idle) return false;
	if (mode == Play && (mismatch || frame >= total)) return true;
	if (mode == Record && frame >= Limit) return true;
	if (mode == Record) {
		quint16 key = qToLittleEndian<quint16>(c->getKeys(c) & 0x3FF);
		inputs.append(reinterpret_cast<const char*>(&key), 2);
		if (++frame % Interval == 0) checks += fingerprint(c);
		return frame >= Limit;
	}
	++frame;
	if (frame % Interval == 0 || frame == total) {
		if (fingerprint(c) != checks.mid(((frame-1) / Interval) * 32, 32)) mismatch = frame;
	}
	return mismatch || frame >= total;
}

QString TasMovie::finish(mCore* c) {
	const Mode previous = mode;
	if (previous == Idle) return {};
	mode = Idle;
	c->rtc.override = rtcType;
	c->rtc.value = rtcValue;
	if (previous == Play) {
		restore(c);
		if (mismatch) return QStringLiteral("TAS fuori sincronia al frame %1. Partita ripristinata.").arg(mismatch);
		return QStringLiteral("TAS %1/%2 frame. Partita ripristinata.").arg(frame).arg(total);
	}
	if (!frame) return QStringLiteral("TAS vuota. Nessun file scritto.");
	if (frame % Interval) checks += fingerprint(c);
	if (!write()) return QStringLiteral("Errore di scrittura TAS in %1").arg(path);
	return QStringLiteral("TAS salvata, %1 frame.").arg(frame);
}
#else
using namespace QGBA;
QString TasMovie::start(mCore*, const QString&, Mode) { return QStringLiteral("GBA required"); }
QString TasMovie::finish(mCore*) { return {}; }
bool TasMovie::advance(mCore*) { return false; }
uint16_t TasMovie::keys() const { return 0; }
#endif
