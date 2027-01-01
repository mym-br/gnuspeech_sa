/***************************************************************************
 *  This program is free software: you can redistribute it and/or modify   *
 *  it under the terms of the GNU General Public License as published by   *
 *  the Free Software Foundation, either version 3 of the License, or      *
 *  (at your option) any later version.                                    *
 *                                                                         *
 *  This program is distributed in the hope that it will be useful,        *
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of         *
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the          *
 *  GNU General Public License for more details.                           *
 *                                                                         *
 *  You should have received a copy of the GNU General Public License      *
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.  *
 ***************************************************************************/

#include "RecordedMovements.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>

#include "Exception.h"
#include "Log.h"

#define FILE_SIGNATURE "gnuspeech_sa_movements"
#define FILE_VERSION 1

namespace {

enum {
	PITCH       = 0,
	VOICE_LEVEL = 1,
	ASP_LEVEL   = 2,
	RADIUS_1    = 7,
	VELUM       = 15,
	NUM_RADII   = 8
};

// Positions in Features: first the radii.
enum {
	F_VELUM = 8,
	F_VOICE = 9,
	F_ASP   = 10,
	F_PITCH = 11
};

// How much each feature counts where two pieces meet.
const double FEATURE_WEIGHT[] = { 0.2, 0.35, 0.35, 0.35, 0.35, 0.35, 0.35, 0.35, 0.3, 0.8, 0.2, 1.0 };

const int NO_TIME = 0xFFFF;
const double INFINITE_COST = std::numeric_limits<double>::max();

const unsigned int MIN_CANDIDATES = 3;   // with fewer, similar sounds are also considered
const unsigned int MAX_CANDIDATES = 150;
const double JOINT_WEIGHT = 0.75;

// Seconds.
const double SLOPE_TIME        = 0.015; // the slopes at a joint are measured over this time
const double MAX_JOINT_SHIFT   = 0.03;
const double SMOOTH_TIME       = 0.04;
const double SMOOTH_TIME_PITCH = 0.15;

bool
isSilence(const std::string& name)
{
	return name == "#";
}

double
squared(double x)
{
	return x * x;
}

int
readByte(std::istream& in)
{
	const int c = in.get();
	if (c < 0) {
		THROW_EXCEPTION(GS::InvalidFileException, "The movements file is truncated.");
	}
	return c;
}

int
readWord(std::istream& in) // little endian
{
	const int low = readByte(in);
	return low + 256 * readByte(in);
}

// Difference between two places in a phrase, when everything from "limit" on is the same.
int
placeDifference(int a, int b, int limit)
{
	return std::abs(std::min(a, limit) - std::min(b, limit));
}

} /* namespace */



namespace GS {
namespace TRMControlModel {

RecordedMovements::RecordedMovements(const std::string& filePath, const Model& model)
		: model_(model)
		, controlRate_(0.0)
{
	load(filePath);
	prepare();
}

// The file has a header in text:
//   gnuspeech_sa_movements <version>
//   # comment
//   control_rate <Hz>
//   scale <minimum> <step>      (one line for each parameter of the tube)
//   sounds <name> <name> ...
//   sentences <number>
// and then the sentences, in binary. Words are little endian.
//   word: number of sounds, word: number of frames
//   for each sound:
//     byte: name, byte: stress (+4: starts a word, +8: ends a word), byte: syllable
//     byte: mismatch * 50
//     word: start (frame), word: end (0xFFFF: the speaker said something else)
//   for each frame:
//     one byte for each parameter: (value - minimum) / step
void
RecordedMovements::load(const std::string& filePath)
{
	std::ifstream in(filePath, std::ios_base::in | std::ios_base::binary);
	if (!in) {
		THROW_EXCEPTION(IOException, "Could not open the file " << filePath << '.');
	}

	std::vector<std::pair<float, float>> scales;
	std::vector<std::string> names;
	int version = 0;
	unsigned int numSentences = 0;
	std::string line;
	while (numSentences == 0 && std::getline(in, line)) {
		std::istringstream lineStream(line);
		std::string key;
		lineStream >> key;
		if (key == FILE_SIGNATURE) {
			lineStream >> version;
		} else if (key == "control_rate") {
			lineStream >> controlRate_;
		} else if (key == "scale") {
			std::pair<float, float> scale;
			lineStream >> scale.first >> scale.second;
			scales.push_back(scale);
		} else if (key == "sounds") {
			std::string name;
			while (lineStream >> name) names.push_back(name);
		} else if (key == "sentences") {
			lineStream >> numSentences;
		}
	}
	if (version != FILE_VERSION || controlRate_ <= 0.0 || scales.size() != NUM_PARAMETERS || numSentences == 0) {
		THROW_EXCEPTION(InvalidFileException, "Invalid header in the movements file " << filePath << '.');
	}

	sentences_.resize(numSentences);
	for (Sentence& sentence : sentences_) {
		sentence.sounds.resize(readWord(in));
		sentence.frames.resize(readWord(in));
		for (Sound& sound : sentence.sounds) {
			const unsigned int nameIndex = readByte(in);
			if (nameIndex >= names.size()) {
				THROW_EXCEPTION(InvalidFileException, "Invalid sound in the movements file " << filePath << '.');
			}
			sound.name = names[nameIndex];
			const int flags = readByte(in);
			sound.stress     = flags & 3;
			sound.startsWord = flags & 4;
			sound.endsWord   = flags & 8;
			sound.syllable   = readByte(in);
			sound.mismatch   = readByte(in) / 50.0f;
			sound.start      = readWord(in);
			sound.end        = readWord(in);
			if (sound.end == NO_TIME) {
				sound.start = sound.end = -1;
			} else if (sound.start > sound.end || sound.end > static_cast<int>(sentence.frames.size())) {
				THROW_EXCEPTION(InvalidFileException, "Invalid time in the movements file " << filePath << '.');
			}
		}
		for (Frame& frame : sentence.frames) {
			for (int i = 0; i < NUM_PARAMETERS; ++i) {
				frame[i] = scales[i].first + scales[i].second * readByte(in);
			}
		}
		setPlaceInPhrase(sentence.sounds);
	}
}

// Finds the pieces, the usual duration of the sounds and the variation of the features.
void
RecordedMovements::prepare()
{
	std::map<std::string, std::vector<double>> logDurations;
	Features sum{}, squareSum{};
	unsigned int count = 0;

	for (const Sentence& sentence : sentences_) {
		const int numFrames = sentence.frames.size();

		for (int i = 0; i < numFrames; ++i) {
			if (sentence.frames[i][VOICE_LEVEL] <= 0.0f) continue;
			const Features f = features(sentence, i);
			for (int j = 0; j < NUM_FEATURES; ++j) {
				sum[j] += f[j];
				squareSum[j] += f[j] * f[j];
			}
			++count;
		}

		// A stop is cut in its closure.
		auto middle = [&](const Sound& s) -> int {
			const int k = kind(s.name);
			return s.start + (s.end - s.start) * (k == 1 || k == 2 || k == 3 ? 0.25 : 0.5);
		};
		for (unsigned int i = 0; i < sentence.sounds.size(); ++i) {
			const Sound& a = sentence.sounds[i];
			if (a.start < 0) continue;
			logDurations[a.name].push_back(std::log(std::max(a.end - a.start, 1)));

			if (i + 1 == sentence.sounds.size()) continue;
			const Sound& b = sentence.sounds[i + 1];
			if (b.start < 0 || std::abs(b.start - a.end) > 1) continue;
			const Piece piece = { &sentence, static_cast<int>(i), middle(a), middle(b) };
			if (piece.end > piece.start + 2 && piece.end < numFrames) {
				pieces_[SoundPair(a.name, b.name)].push_back(piece);
			}
		}
	}

	for (int j = 0; j < NUM_FEATURES; ++j) {
		const double mean = sum[j] / count;
		deviation_[j] = std::sqrt(std::max(squareSum[j] / count - mean * mean, 1.0e-6));
	}
	for (auto& item : logDurations) {
		std::vector<double>& v = item.second;
		std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
		const double median = v[v.size() / 2];
		double variance = 0.0;
		for (double d : v) variance += squared(d - median) / v.size();
		durations_[item.first] = Duration{ median, std::max(std::sqrt(variance), 0.15) };
	}
}

RecordedMovements::Features
RecordedMovements::features(const Sentence& sentence, int frame)
{
	const int last = static_cast<int>(sentence.frames.size()) - 1;
	const Frame& p = sentence.frames[std::max(0, std::min(frame, last))];
	Features f;
	for (int i = 0; i < NUM_RADII; ++i) f[i] = p[RADIUS_1 + i];
	f[F_VELUM] = p[VELUM];
	f[F_VOICE] = p[VOICE_LEVEL];
	f[F_ASP]   = p[ASP_LEVEL];
	f[F_PITCH] = p[PITCH];
	return f;
}

// Converts the output of the text parser.
// Inside a word, "." starts a syllable, "/_" a foot and "/*" the tonic foot.
std::vector<RecordedMovements::Sound>
RecordedMovements::parse(const char* phoneticStringChunk) const
{
	std::vector<Sound> sounds;
	int syllable = 0;
	auto addSilence = [&]() {
		if (sounds.empty() || !isSilence(sounds.back().name)) {
			sounds.push_back(Sound{ "#", STRESS_NONE, true, true, syllable, 0, 0, 0.0f, -1, -1 });
		}
	};

	std::istringstream in(phoneticStringChunk);
	std::string word;
	addSilence();
	for (int chunkMarkers = 0; in >> word; ) {
		if (word == "/c") {
			if (++chunkMarkers == 2) break;
			continue;
		}
		if (word == "#" || word == "^") {
			addSilence();
			continue;
		}
		if (word == "//" || word == "/w" || word == "/l" || (word.size() == 2 && word[0] == '/' && std::isdigit(static_cast<unsigned char>(word[1])))) {
			continue;
		}

		const unsigned int firstSound = sounds.size();
		int stress = STRESS_NONE;
		std::string name;
		++syllable;
		auto addSound = [&]() {
			if (name.empty()) return;
			if (sounds.size() > firstSound) {
				// The second part of a diphthong belongs to the vowel.
				Sound& last = sounds.back();
				const bool glide = name == "i" || name == "u" || name == "uu" || name == "uh" || (name == "r" && (last.name == "uh" || last.name == "er"));
				if (glide && last.syllable == syllable && isVowel(last.name) && last.name.find('_') == std::string::npos) {
					if ((name == "u" || name == "uu") && (last.name == "a" || last.name == "aa" || last.name == "ah")) {
						last.name = "ah_uu"; // the dictionary has several forms of it
					} else if (name != last.name || name == "r") {
						last.name += '_' + name;
					}
					name.clear();
					return;
				}
			}
			if (model_.postureList().find(name) != nullptr) {
				sounds.push_back(Sound{ name, stress, false, false, syllable, 0, 0, 0.0f, -1, -1 });
			}
			name.clear();
		};
		for (char c : word) {
			switch (c) {
			case '.': addSound(); ++syllable; stress = STRESS_NONE;  break;
			case '/': addSound();             stress = STRESS_FOOT;  break;
			case '*': addSound();             stress = STRESS_TONIC; break;
			case '_':
			case '"': addSound(); break;
			case '\'': break;
			default: name += c;
			}
		}
		addSound();
		if (sounds.size() > firstSound) {
			sounds[firstSound].startsWord = true;
			sounds.back().endsWord = true;
		}
	}
	addSilence();

	setPlaceInPhrase(sounds);
	return sounds;
}

void
RecordedMovements::setPlaceInPhrase(std::vector<Sound>& sounds)
{
	int pause = sounds.empty() ? 0 : sounds.back().syllable;
	for (auto iter = sounds.rbegin(); iter != sounds.rend(); ++iter) {
		if (isSilence(iter->name)) pause = iter->syllable;
		iter->syllablesToPause = pause - iter->syllable;
	}
	pause = 0;
	for (Sound& sound : sounds) {
		if (isSilence(sound.name)) pause = sound.syllable;
		sound.syllablesFromPause = std::max(sound.syllable - pause - 1, 0);
	}
}

// Sounds of the same kind are made in a similar way.
int
RecordedMovements::kind(const std::string& name) const
{
	if (isSilence(name)) return 0;
	const Posture* posture = model_.postureList().find(name.substr(0, name.find('_')));
	if (posture == nullptr) return -1;
	auto is = [&](const char* category) { return posture->findCategory(category) != nullptr; };
	if (is("affricate")) return 3;
	if (is("stopped"))   return is("voiced") ? 2 : 1;
	if (is("fricative")) return is("voiced") ? 5 : 4;
	if (is("nasal"))     return 6;
	if (is("vocoid"))    return 9;
	if (is("hlike"))     return 8;
	return 7; // liquids and glides
}

bool
RecordedMovements::isVowel(const std::string& name) const
{
	return kind(name) == 9;
}

// Where a consonant is made: the narrowest section of the tube.
int
RecordedMovements::place(const std::string& name) const
{
	const Posture* posture = model_.postureList().find(name);
	if (posture == nullptr) return -1;
	int narrowest = 0;
	for (int i = 1; i < NUM_RADII; ++i) {
		if (posture->getParameterTarget(RADIUS_1 + i) < posture->getParameterTarget(RADIUS_1 + narrowest)) narrowest = i;
	}
	return narrowest;
}

double
RecordedMovements::substitutionCost(const std::string& wanted, const std::string& found) const
{
	if (wanted == found) return 0.0;
	if (isSilence(wanted) || isSilence(found)) return INFINITE_COST;
	const int kind1 = kind(wanted);
	const int kind2 = kind(found);
	if (kind1 == 9 || kind2 == 9) return kind1 == kind2 ? 4.0 : 12.0;

	double cost = 1.0;
	if (kind1 != kind2) {
		// Stops and fricatives: 1 and 4 are voiceless, 2 and 5 are voiced.
		const int first = std::min(kind1, kind2);
		const bool onlyVoicing = (first == 1 || first == 4) && std::max(kind1, kind2) == first + 1;
		cost += onlyVoicing ? 1.5 : 4.0;
	}
	// At another place, the mouth would not be closed on both sides of the joint.
	const int distance = std::abs(place(wanted) - place(found));
	if (distance > 0) cost += 3.0 + 0.5 * distance;
	return cost;
}

double
RecordedMovements::soundCost(const Sound& wanted, const Sound& found) const
{
	const bool vowel = isVowel(wanted.name);
	double cost = 0.0;
	if (wanted.stress != found.stress) {
		cost += (wanted.stress != STRESS_NONE && found.stress != STRESS_NONE ? 0.5 : 1.0) * (vowel ? 1.0 : 0.35);
	}
	cost += found.mismatch * (wanted.stress != STRESS_NONE ? 3.0 : 1.5);
	if (wanted.startsWord != found.startsWord) cost += 0.25;
	if (wanted.endsWord != found.endsWord) cost += 0.25;
	cost += placeDifference(wanted.syllablesToPause, found.syllablesToPause, 2) * (vowel ? 0.5 : 0.25);
	cost += placeDifference(wanted.syllablesToPause, found.syllablesToPause, 7) * 0.06;
	cost += placeDifference(wanted.syllablesFromPause, found.syllablesFromPause, 2) * 0.25;

	// Avoid the sounds which are unusually short or long.
	if (!isSilence(wanted.name)) {
		const Duration& usual = durations_.at(found.name);
		const double deviation = std::abs(std::log(std::max(found.end - found.start, 1)) - usual.mean) / usual.deviation;
		cost += 0.25 * std::min(squared(std::max(deviation - 1.0, 0.0)), 6.0);
	}
	return cost;
}

double
RecordedMovements::neighborCost(const std::vector<Sound>& wanted, int i, const std::vector<Sound>& found, int j) const
{
	const bool noWanted = i < 0 || i >= static_cast<int>(wanted.size());
	const bool noFound  = j < 0 || j >= static_cast<int>(found.size());
	if (noWanted && noFound) return 0.0;
	if (noWanted || noFound) return 0.8;
	if (wanted[i].name == found[j].name) return 0.0;
	return kind(wanted[i].name) == kind(found[j].name) ? 0.35 : 0.8;
}

double
RecordedMovements::pieceCost(const std::vector<Sound>& sounds, int i, const Piece& piece) const
{
	const std::vector<Sound>& found = piece.sentence->sounds;
	const int j = piece.sound;
	return soundCost(sounds[i], found[j]) + soundCost(sounds[i + 1], found[j + 1])
		+ neighborCost(sounds, i - 1, found, j - 1) + neighborCost(sounds, i + 2, found, j + 2);
}

// How well the movement goes on, from a frame of one sentence to a frame of another one.
double
RecordedMovements::stepCost(const Sentence& a, int frameA, const Sentence& b, int frameB) const
{
	const int slopeFrames = std::lround(SLOPE_TIME * controlRate_);
	const Features a1 = features(a, frameA), a2 = features(a, frameA + slopeFrames);
	const Features b1 = features(b, frameB), b2 = features(b, frameB + slopeFrames);
	const bool voiced = a1[F_VOICE] > 0.0f && b1[F_VOICE] > 0.0f;

	double cost = 0.0;
	for (int i = 0; i < NUM_FEATURES; ++i) {
		if (i == F_PITCH && !voiced) continue;
		const double step  = std::abs(a1[i] - b1[i]) / deviation_[i];
		const double slope = std::abs((a2[i] - a1[i]) - (b2[i] - b1[i])) / deviation_[i];
		cost += FEATURE_WEIGHT[i] * (0.5 * std::min(step, 4.0) + 0.25 * std::min(slope, 4.0));
	}
	return cost;
}

double
RecordedMovements::jointCost(const Piece& a, const Piece& b) const
{
	if (a.sentence == b.sentence && a.sound + 1 == b.sound) return 0.0; // no joint
	return 0.35 + stepCost(*a.sentence, a.end, *b.sentence, b.start);
}

std::vector<RecordedMovements::Candidate>
RecordedMovements::findCandidates(const std::vector<Sound>& sounds, int i) const
{
	const SoundPair wanted(sounds[i].name, sounds[i + 1].name);
	std::vector<Candidate> candidates;
	auto add = [&](const std::vector<Piece>& pieces, double cost) {
		for (const Piece& piece : pieces) {
			candidates.push_back(Candidate{ piece, cost + pieceCost(sounds, i, piece), INFINITE_COST, 0 });
		}
	};

	auto iter = pieces_.find(wanted);
	if (iter != pieces_.end()) add(iter->second, 0.0);
	if (candidates.size() < MIN_CANDIDATES) {
		for (const auto& item : pieces_) {
			const double cost1 = substitutionCost(wanted.first, item.first.first);
			const double cost2 = substitutionCost(wanted.second, item.first.second);
			if (item.first != wanted && cost1 < INFINITE_COST && cost2 < INFINITE_COST) add(item.second, cost1 + cost2);
		}
	}
	if (candidates.empty()) {
		THROW_EXCEPTION(UnavailableResourceException, "No movement from \"" << wanted.first << "\" to \"" << wanted.second << "\".");
	}

	const unsigned int count = std::min<unsigned int>(candidates.size(), MAX_CANDIDATES);
	std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(),
			[](const Candidate& a, const Candidate& b) { return a.cost < b.cost; });
	candidates.resize(count);
	return candidates;
}

// Finds the sequence of pieces with the lowest total cost.
std::vector<RecordedMovements::Piece>
RecordedMovements::choosePieces(const std::vector<Sound>& sounds) const
{
	const int numPieces = sounds.size() - 1;
	std::vector<std::vector<Candidate>> candidates(numPieces);
	for (int i = 0; i < numPieces; ++i) {
		candidates[i] = findCandidates(sounds, i);
		for (Candidate& c : candidates[i]) {
			if (i == 0) {
				c.pathCost = c.cost;
				continue;
			}
			for (unsigned int j = 0; j < candidates[i - 1].size(); ++j) {
				const Candidate& previous = candidates[i - 1][j];
				if (previous.pathCost + c.cost >= c.pathCost) continue;
				const double cost = previous.pathCost + c.cost + JOINT_WEIGHT * jointCost(previous.piece, c.piece);
				if (cost < c.pathCost) {
					c.pathCost = cost;
					c.previous = j;
				}
			}
		}
	}

	std::vector<Piece> pieces(numPieces);
	int best = std::min_element(candidates.back().begin(), candidates.back().end(),
			[](const Candidate& a, const Candidate& b) { return a.pathCost < b.pathCost; }) - candidates.back().begin();
	for (int i = numPieces - 1; i >= 0; --i) {
		pieces[i] = candidates[i][best].piece;
		best = candidates[i][best].previous;
	}
	return pieces;
}

// Moves the end of a and the start of b to where the two movements meet best.
void
RecordedMovements::adjustJoint(Piece& a, Piece& b) const
{
	if (a.sentence == b.sentence && a.sound + 1 == b.sound) return;

	const int maxShift = std::lround(MAX_JOINT_SHIFT * controlRate_);
	const int maxShiftA = std::min(maxShift, (a.end - a.start) / 4);
	const int maxShiftB = std::min(maxShift, (b.end - b.start) / 4);
	const int lastFrameA = static_cast<int>(a.sentence->frames.size()) - 1;
	double bestCost = INFINITE_COST;
	int end = a.end, start = b.start;
	for (int i = -maxShiftA; i <= std::min(maxShiftA, lastFrameA - a.end); ++i) {
		for (int j = std::max(-maxShiftB, -b.start); j <= maxShiftB; ++j) {
			const double cost = stepCost(*a.sentence, a.end + i, *b.sentence, b.start + j)
				+ 7.5 * (std::abs(i) + std::abs(j)) / controlRate_;
			if (cost < bestCost) {
				bestCost = cost;
				end   = a.end + i;
				start = b.start + j;
			}
		}
	}
	a.end = end;
	b.start = start;
}

// Puts the pieces one after the other. At each joint, both sides are bent to meet half-way.
std::vector<RecordedMovements::Frame>
RecordedMovements::join(const std::vector<Piece>& pieces) const
{
	std::vector<Frame> frames;
	for (const Piece& piece : pieces) {
		const auto begin = piece.sentence->frames.begin();
		frames.insert(frames.end(), begin + piece.start, begin + piece.end);
	}

	const int numFrames = frames.size();
	std::vector<Frame> correction(numFrames, Frame{});
	int joint = 0;
	for (unsigned int i = 1; i < pieces.size(); ++i) {
		joint += pieces[i - 1].end - pieces[i - 1].start;
		const Frame& left  = pieces[i - 1].sentence->frames[pieces[i - 1].end];
		const Frame& right = pieces[i].sentence->frames[pieces[i].start];
		const bool voiced = left[VOICE_LEVEL] > 0.0f && right[VOICE_LEVEL] > 0.0f;
		for (int p = 0; p < NUM_PARAMETERS; ++p) {
			const bool source = p == PITCH || p == VOICE_LEVEL;
			if ((source && !voiced) || (p > ASP_LEVEL && p < RADIUS_1)) continue;
			const float step = right[p] - left[p];
			const int length = std::lround((p == PITCH ? SMOOTH_TIME_PITCH : SMOOTH_TIME) * controlRate_);
			for (int k = 0; k < length; ++k) {
				const float half = 0.5f * step * (1.0f - static_cast<float>(k) / length);
				if (joint + k < numFrames) correction[joint + k][p] -= half;
				if (joint - k - 1 >= 0)    correction[joint - k - 1][p] += half;
			}
		}
	}
	for (int i = 0; i < numFrames; ++i) {
		for (int p = 0; p < NUM_PARAMETERS; ++p) {
			// A source which is off stays off.
			if ((p == VOICE_LEVEL || p == ASP_LEVEL) && frames[i][p] <= 0.0f) continue;
			frames[i][p] += correction[i][p];
		}
	}
	return frames;
}

void
RecordedMovements::generateOutput(const char* phoneticStringChunk, double tempo, std::ostream& trmParamStream) const
{
	std::vector<Piece> pieces = choosePieces(parse(phoneticStringChunk));
	for (unsigned int i = 1; i < pieces.size(); ++i) {
		adjustJoint(pieces[i - 1], pieces[i]);
	}
	if (Log::debugEnabled) {
		for (const Piece& piece : pieces) {
			printf("Movement %s -> %s: sentence %d, sound %d, frames %d to %d\n",
				piece.sentence->sounds[piece.sound].name.c_str(), piece.sentence->sounds[piece.sound + 1].name.c_str(),
				static_cast<int>(piece.sentence - &sentences_[0]), piece.sound, piece.start, piece.end);
		}
	}
	const std::vector<Frame> frames = join(pieces);

	for (double time = 0.0; time < frames.size(); time += tempo) {
		const Frame& frame = frames[static_cast<int>(time)];
		for (int p = 0; p < NUM_PARAMETERS; ++p) {
			float value = frame[p];
			if (p >= RADIUS_1 && p < RADIUS_1 + NUM_RADII) {
				value = std::exp(value);
			} else if (p == VOICE_LEVEL || p == ASP_LEVEL) {
				value = std::max(0.0f, std::min(value, 60.0f));
			} else if (p == VELUM) {
				value = std::max(0.0f, value);
			}
			trmParamStream << value << (p + 1 < NUM_PARAMETERS ? ' ' : '\n');
		}
	}
}

} /* namespace TRMControlModel */
} /* namespace GS */
