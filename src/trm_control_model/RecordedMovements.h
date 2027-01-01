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

#ifndef TRM_CONTROL_MODEL_RECORDED_MOVEMENTS_H_
#define TRM_CONTROL_MODEL_RECORDED_MOVEMENTS_H_

#include <array>
#include <istream>
#include <map>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "Model.h"



namespace GS {
namespace TRMControlModel {

// Speaks with the movements of a real speaker, instead of the rules.
//
// The data file contains sentences: their sounds, with the time of each one,
// and the parameters of the tube (one frame per control period) that make it
// say the sentence as the speaker did. There is no recorded sound in it.
//
// For each pair of neighboring sounds in the text, the movement from the middle
// of the first to the middle of the second is taken from one of the sentences.
// The pieces are chosen so that their surroundings are similar to the text,
// and so that each one starts near the place where the previous one ends.
// The remaining steps at the joints are then smoothed.
class RecordedMovements {
public:
	RecordedMovements(const std::string& filePath, const Model& model);

	double controlRate() const { return controlRate_; }

	// Writes the parameters of the tube for one chunk of the phonetic string.
	void generateOutput(const char* phoneticStringChunk, double tempo, std::ostream& trmParamStream) const;
private:
	enum {
		NUM_PARAMETERS = 16,
		NUM_FEATURES = 12
	};
	enum Stress {
		STRESS_NONE,
		STRESS_FOOT,
		STRESS_TONIC
	};

	// The order is the same as in the parameter file of the tube. The radii are logarithms.
	typedef std::array<float, NUM_PARAMETERS> Frame;
	// What is compared where two pieces meet.
	typedef std::array<float, NUM_FEATURES> Features;

	struct Sound {
		std::string name; // one posture, or two for a diphthong ("ah_i")
		int stress;
		bool startsWord;
		bool endsWord;
		int syllable;
		int syllablesToPause;
		int syllablesFromPause;
		// Only for the sentences in the file:
		float mismatch; // how far the sound is from its name (0: as written)
		int start; // frame, < 0 if the speaker said something else
		int end;
	};
	struct Sentence {
		std::vector<Sound> sounds;
		std::vector<Frame> frames;
	};
	// A movement, from the middle of a sound to the middle of the next one.
	struct Piece {
		const Sentence* sentence;
		int sound;
		int start; // frame
		int end;
	};
	struct Candidate {
		Piece piece;
		double cost;
		double pathCost;
		int previous;
	};
	struct Duration {
		double mean; // of the logarithm
		double deviation;
	};
	typedef std::pair<std::string, std::string> SoundPair;

	RecordedMovements(const RecordedMovements&) = delete;
	RecordedMovements& operator=(const RecordedMovements&) = delete;

	void load(const std::string& filePath);
	void prepare();
	std::vector<Sound> parse(const char* phoneticStringChunk) const;
	static void setPlaceInPhrase(std::vector<Sound>& sounds);

	int kind(const std::string& name) const;
	bool isVowel(const std::string& name) const;
	int place(const std::string& name) const;
	double substitutionCost(const std::string& wanted, const std::string& found) const;
	double soundCost(const Sound& wanted, const Sound& found) const;
	double neighborCost(const std::vector<Sound>& wanted, int i, const std::vector<Sound>& found, int j) const;
	double pieceCost(const std::vector<Sound>& sounds, int i, const Piece& piece) const;
	double stepCost(const Sentence& a, int frameA, const Sentence& b, int frameB) const;
	double jointCost(const Piece& a, const Piece& b) const;

	std::vector<Candidate> findCandidates(const std::vector<Sound>& sounds, int i) const;
	std::vector<Piece> choosePieces(const std::vector<Sound>& sounds) const;
	void adjustJoint(Piece& a, Piece& b) const;
	std::vector<Frame> join(const std::vector<Piece>& pieces) const;

	static Features features(const Sentence& sentence, int frame);

	const Model& model_;
	double controlRate_;
	std::vector<Sentence> sentences_;
	std::map<SoundPair, std::vector<Piece>> pieces_;
	std::map<std::string, Duration> durations_;
	Features deviation_;
};

} /* namespace TRMControlModel */
} /* namespace GS */

#endif /* TRM_CONTROL_MODEL_RECORDED_MOVEMENTS_H_ */
