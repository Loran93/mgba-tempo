// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <QByteArray>
#include <QString>
#include <mgba/core/core.h>
#ifdef M_CORE_GBA
#include <mgba/internal/gba/savedata.h>
#endif

namespace QGBA {
// Access only from the core thread or while it is interrupted.
class TasMovie {
public:
	enum Mode { Idle, Record, Play };
	enum { Interval = 300, Limit = 216000 };
	Mode mode = Idle;
	int frame = 0;
	int total = 0;
	int mismatch = 0;

	QString start(mCore*, const QString& file, Mode);
	QString finish(mCore*);
	// Called once after a completed frame, before polling the next input.
	bool advance(mCore*);
	uint16_t keys() const;
	static QByteArray fingerprint(mCore*);

private:
	QString path;
	QByteArray state, save, inputs, checks, backup;
#ifdef M_CORE_GBA
	GBASavedata original{};
#endif
	mRTCGenericType rtcType{};
	qint64 rtcValue = 0;
	qint64 epoch = 0;
	quint32 crc = 0;
	uint32_t oldKeys = 0;
	bool write();
	QString read(mCore*);
	void restore(mCore*);
};
}
