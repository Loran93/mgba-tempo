// SPDX-License-Identifier: MPL-2.0
#include "BgmReplacer.h"
#include "TasMovie.h"
#include <QCoreApplication>
#include <QFile>
#include <QDateTime>
#include <QDir>
#include <QProcess>
#include <QVector>
#include <QTextStream>
#include <QtEndian>
#include <mgba/core/blip_buf.h>
#include <mgba/core/log.h>
#include <mgba-util/vfs.h>
#include <cmath>

#ifdef BUILD_SDL
extern "C" {
void (*mSDLAudioPostMix)(int16_t*, int, int) = nullptr;
}
#endif

using namespace QGBA;

static int run(mCore* c, const QStringList& args) {
	const bool capture = args[1] == "--record";
	const bool native = !capture && args.size() == 6;
	const int speed = capture ? 1 : args[3].toInt();
	if (speed < 1 || speed > 16) return 2;
	QByteArray input;
	if (capture) {
		// Read one little-endian GBA key mask per frame for scripted tests.
		QFile state(args[3]), keys(args[4]);
		if (!state.open(QIODevice::ReadOnly) || !keys.open(QIODevice::ReadOnly) ||
		    keys.size() < 2 || keys.size() > 2 * TasMovie::Limit || keys.size() % 2 ||
		    state.size() > 4 * 1024 * 1024) return 2;
		QByteArray bytes = state.readAll();
		auto* vf = VFileFromMemory(bytes.data(), bytes.size());
		if (!vf) return 2;
		bool loaded = mCoreLoadStateNamed(c, vf, 0);
		vf->close(vf);
		if (!loaded) return 2;
		input = keys.readAll();
	}
	BgmReplacer bgm(c);
	TasMovie movie;
	QString filename = capture ? args[5] : args[2];
	if (capture && (!filename.endsWith(".fftas") || QFile::exists(filename))) return 2;
	QString error = movie.start(c, filename, capture ? TasMovie::Record : TasMovie::Play);
	if (!error.isEmpty()) {
		fprintf(stderr, "%s\n", qPrintable(error));
		return 2;
	}
	bgm.onReset(c);
	QFile pcm;
	if (native) {
		pcm.setFileName(args[5]);
		if (!pcm.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return 2;
	}
	c->setAudioBufferSize(c, 4096);
	for (int ch = 0; ch < 2; ++ch) {
		blip_set_rates(c->getAudioChannel(c, ch), c->frequency(c), 48000.0 / speed);
	}
	const int frames = capture ? input.size() / 2 : movie.total;
	QTextStream csv(stdout);
	csv << "frame,speed,keys,starts,peak,rms,clipped,checkpoint\n";
	QStringList starts;
	bgm.setEffectObserver([&](uint32_t id) { starts.append(QString::number(id, 16)); });
	int effects = 0, clipped = 0;
	for (int i = 0; i < frames; ++i) {
		auto keys = capture ? qFromLittleEndian<quint16>(reinterpret_cast<const uchar*>(input.constData()+2*i)) : movie.keys();
		c->setKeys(c, keys);
		c->runFrame(c);
		starts.clear();
		bgm.onFrame(c, speed);
		// Feed the actual stereo output to the same mixer used by the frontends.
		int16_t audio[4096];
		int n = blip_read_samples(c->getAudioChannel(c, 0), audio, 2048, 1);
		if (blip_read_samples(c->getAudioChannel(c, 1), audio + 1, 2048, 1) != n) return 2;
		if (native) {
			int16_t raw[4096];
			for (int j = 0; j < n * 2; ++j) raw[j] = qToLittleEndian(audio[j]);
			if (pcm.write(reinterpret_cast<const char*>(raw), 4 * n) != 4 * n) return 2;
		}
		bool done = movie.advance(c);
		BgmReplacer::mixActive(audio, n, 48000);
		int peak = 0, clips = 0;
		double power = 0;
		for (int j = 0; j < n * 2; ++j) {
			int v = audio[j];
			peak = std::max(peak, std::abs(v));
			power += double(v) * v;
			if (v == 32767 || v == -32768) ++clips;
		}
		clipped += clips;
		effects += starts.size();
		csv << i+1 << ',' << speed << ',' << keys << ',' << starts.join('|') << ','
		    << peak << ',' << (n ? std::sqrt(power / (n*2)) : 0.0) << ',' << clips << ',';
		if ((i+1) % TasMovie::Interval == 0 || i+1 == frames) {
			csv << (movie.mismatch ? "desync" : capture ? "record" : "ok");
		}
		csv << '\n';
		if (done) break;
	}
	if (native && !pcm.flush()) return 2;
	QString result = movie.finish(c);
	fprintf(stderr, "%s  SFX=%d  clipped=%d\n", qPrintable(result), effects, clipped);
	return movie.mismatch ? 3 : capture && !QFile::exists(filename) ? 2 : 0;
}

// Run each speed in a fresh process so filters, buffers and timing start clean.
static int suite(const QStringList& args) {
	QDir dir;
	const QString name = QStringLiteral("TAS-") + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss-zzz");
	if (!dir.mkdir(name) || !dir.cd(name)) return 2;
	QFile report(dir.filePath("summary.csv"));
	QFile diff(dir.filePath("differences.csv"));
	if (!report.open(QIODevice::WriteOnly) || !diff.open(QIODevice::WriteOnly)) return 2;
	QTextStream summary(&report), changes(&diff);
	summary << "speed,exit_code,frames,checkpoints_ok,sfx_starts,changed_frames,clipped_samples\n";
	changes << "speed,frame,starts_1x,starts_test\n";
	QVector<QByteArray> baseline;
	fprintf(stderr, "%s\n", qPrintable(dir.absolutePath()));
	for (int speed : {1, 2, 4}) {
		QString path = dir.filePath(QString::number(speed) + "x.csv");
		QProcess proc;
		proc.setProcessChannelMode(QProcess::ForwardedErrorChannel);
		proc.setStandardOutputFile(path);
		fprintf(stderr, "%dx ... ", speed);
		proc.start(QCoreApplication::applicationFilePath(), {args[1], args[2], QString::number(speed)});
		if (!proc.waitForStarted() || !proc.waitForFinished(-1)) return 2;
		QFile rows(path);
		if (!rows.open(QIODevice::ReadOnly)) return 2;
		rows.readLine();
		int frames = 0, checks = 0, starts = 0, changed = 0, clips = 0;
		while (!rows.atEnd()) {
			auto row = rows.readLine().trimmed().split(',');
			if (row.size() != 8) return 2;
			if (speed == 1) baseline.append(row[3]);
			else if (baseline.value(frames) != row[3]) {
				changes << speed << ',' << frames+1 << ',' << baseline.value(frames) << ',' << row[3] << '\n';
				++changed;
			}
			++frames;
			if (!row[3].isEmpty()) starts += 1 + row[3].count('|');
			clips += row[6].toInt();
			if (row[7] == "ok") ++checks;
		}
		int code = proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : 4;
		if (!code && (!frames || frames != baseline.size())) code = 4;
		summary << speed << ',' << code << ',' << frames << ',' << checks << ','
		        << starts << ',' << changed << ',' << clips << '\n';
		summary.flush();
		changes.flush();
		if (code) return code;
	}
	return 0;
}

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	mLogger logger{};
	logger.log = [](mLogger*, int, mLogLevel, const char*, va_list) {};
	mLogSetDefaultLogger(&logger);
	auto args = app.arguments();
	if (args.size() == 3 && args[1] != "--record") return suite(args);
	const bool native = args.size() == 6 && args[4] == "--native" && args[1] != "--record";
	if (!native && args.size() != 4 && !(args.size() == 6 && args[1] == "--record")) {
		fprintf(stderr, "tas-check game.gba replay.fftas (1x, 2x, 4x)\n"
		                "tas-check game.gba replay.fftas speed [--native output.pcm] > report.csv\n"
		                "tas-check --record game.gba state.ss1 keys.bin new.fftas > report.csv\n");
		return 2;
	}
	if (args[1] == "--record" && args.size() != 6) return 2;
	auto rom = QFile::encodeName(args[args[1] == "--record" ? 2 : 1]);
	auto* c = mCoreFind(rom.constData());
	if (!c || !c->init(c)) return 2;
	mCoreInitConfig(c, "tas-check");
	std::vector<color_t> pixels(256 * 256);
	c->setVideoBuffer(c, pixels.data(), 256);
	int status = 2;
	if (c->platform(c) == mPLATFORM_GBA && mCoreLoadFile(c, rom.constData())) {
		c->reset(c);
		status = run(c, args);
	}
	mCoreConfigDeinit(&c->config);
	c->deinit(c);
	return status;
}
