#pragma once

#include "BRDFileBase.h"

#include <deque>
#include <string>
#include <vector>

// Tebo-ICT View (*.tvw) board file reader.
// Format layout based on reverse engineering by Pavel Kovalenko
// (github.com/nitrocaster/eagleview, MIT) and community findings on
// OpenBoardView issue #291 / PR #366.
class TVWFile : public BRDFileBase {
  public:
	explicit TVWFile(std::vector<char> &buf);

	static bool verifyFormat(const std::vector<char> &buf);

  private:
	// Stable backing storage for const char* pointers stored in BRDFileBase.
	std::deque<std::string> pool_;
	const char *intern(const std::string &s);
};
