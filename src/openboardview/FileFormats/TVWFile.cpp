#include "TVWFile.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Vec2 {
	int32_t x = 0;
	int32_t y = 0;
};

// Bounds-checked little-endian binary reader over an in-memory buffer.
class Cursor {
  public:
	Cursor(const char *data, size_t size)
	    : data_(reinterpret_cast<const uint8_t *>(data))
	    , size_(size)
	    , pos_(0) {}

	size_t remaining() const {
		return size_ - pos_;
	}

	void skip(size_t n) {
		if (n > remaining()) throw std::runtime_error("unexpected end of file");
		pos_ += n;
	}

	uint8_t readU8() {
		if (1 > remaining()) throw std::runtime_error("unexpected end of file");
		return data_[pos_++];
	}

	bool readBool8() {
		uint8_t v = readU8();
		if (v > 1) throw std::runtime_error("invalid boolean value in stream");
		return v != 0;
	}

	uint16_t readU16() {
		if (2 > remaining()) throw std::runtime_error("unexpected end of file");
		uint16_t v = static_cast<uint16_t>(data_[pos_]) | (static_cast<uint16_t>(data_[pos_ + 1]) << 8);
		pos_ += 2;
		return v;
	}

	uint32_t readU32() {
		if (4 > remaining()) throw std::runtime_error("unexpected end of file");
		uint32_t v = static_cast<uint32_t>(data_[pos_]) | (static_cast<uint32_t>(data_[pos_ + 1]) << 8) |
		             (static_cast<uint32_t>(data_[pos_ + 2]) << 16) | (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
		pos_ += 4;
		return v;
	}

	int32_t readS32() {
		return static_cast<int32_t>(readU32());
	}

	float readFloat() {
		uint32_t bits = readU32();
		float v       = 0.0f;
		std::memcpy(&v, &bits, sizeof(v));
		return v;
	}

	Vec2 readVec2() {
		Vec2 v;
		v.x = readS32();
		v.y = readS32();
		return v;
	}

	std::string readString() {
		uint8_t len = readU8();
		if (len > remaining()) throw std::runtime_error("unexpected end of file");
		std::string s(reinterpret_cast<const char *>(data_ + pos_), len);
		pos_ += len;
		return s;
	}

	void skipString() {
		uint8_t len = readU8();
		skip(len);
	}

  private:
	const uint8_t *data_;
	size_t size_;
	size_t pos_;
};

void require(bool cond, const char *msg) {
	if (!cond) throw std::runtime_error(msg);
}

// Decode the simple position-dependent character substitution cipher used on
// TVW header strings.
void decodeHeaderString(std::string &s) {
	for (size_t i = 0; i < s.size(); ++i) {
		int c = static_cast<unsigned char>(s[i]);
		if (c >= 'a' && c <= 'j') {
			int x = c - static_cast<int>(i % 3) - 4;
			if (x < 'a') x += 10;
			s[i] = static_cast<char>(154 - x);
		} else if (c >= 'k' && c <= 'z') {
			int x = c - static_cast<int>(i % 10) - 5;
			if (x < 'k') x += 16;
			s[i] = static_cast<char>(x);
		} else if (c >= 'A' && c <= 'Z') {
			int x = c + static_cast<int>(i % 10) + 5;
			if (x > 'Z') x -= 26;
			s[i] = static_cast<char>(x);
		} else if (c >= '0' && c <= '9') {
			int x = c + static_cast<int>(i % 3) + 4;
			if (x > '9') x -= 10;
			s[i] = static_cast<char>(x + 49);
		}
	}
}

// TVW coordinates are 2-decimal fixed point (centi-mil); OBV uses integer mil.
inline BRDPoint toPoint(Vec2 v) {
	return BRDPoint(v.x / 100, v.y / 100);
}

// Layer type enum values in the TVW stream.
constexpr uint32_t kLayerTop    = 1;
constexpr uint32_t kLayerBottom = 2;
constexpr uint32_t kLayerSignal = 3;
constexpr uint32_t kLayerPlane  = 4;
constexpr uint32_t kLayerDrill  = 11;
constexpr uint32_t kLayerRoul   = 12;

bool isCopperLayerType(uint32_t layerType) {
	return layerType == kLayerTop || layerType == kLayerBottom || layerType == kLayerSignal || layerType == kLayerPlane;
}

uint32_t defaultLayerColor(uint32_t layerType, size_t innerIndex) {
	// ImGui ABGR format (alpha = 0x99 for readable layering under parts/pins).
	if (layerType == kLayerTop) return 0x994466E0u;    // copper red-orange
	if (layerType == kLayerBottom) return 0x99E08844u; // cool blue
	static const uint32_t kInnerPalette[] = {
	    0x9944C866u, // green
	    0x99C8C844u, // cyan
	    0x9944B8E0u, // amber
	    0x99C866C8u, // magenta
	    0x9988C844u, // teal
	    0x99E088B8u, // lavender
	};
	return kInnerPalette[innerIndex % (sizeof(kInnerPalette) / sizeof(kInnerPalette[0]))];
}

// Object type enum values in the TVW stream.
constexpr uint32_t kObjThrough = 1;
constexpr uint32_t kObjLogic   = 3;

// Shape type enum values in LogicLayer::LoadShapes.
constexpr uint32_t kShapeRound     = 0;
constexpr uint32_t kShapeRect      = 1;
constexpr uint32_t kShapeRoundRect = 3;
constexpr uint32_t kShapePoly      = 5;

struct PadInfo {
	int32_t net   = -1;
	Vec2 pos      = {};
	double radius = 0.5;
	bool hasHole  = false;
};

struct RawTrace {
	BRDPoint p1;
	BRDPoint p2;
	float width = 5.0f;
	int32_t net = -1;
};

struct RawVia {
	BRDPoint pos;
	float radius = 5.0f;
	int32_t net  = -1;
};

struct LayerData {
	std::string name;
	uint32_t layerType = 0;
	std::vector<PadInfo> pads;
	std::vector<RawTrace> traces;
};

uint32_t detectObjectType(Cursor &cur) {
	for (uint32_t i = 0; i < 4; ++i) {
		uint32_t t = cur.readU32();
		if (t != 0) return t;
	}
	return 0;
}

void parseLines(Cursor &cur, uint32_t shapeCount, const std::vector<double> &shapeRadii, std::vector<RawTrace> *outTraces) {
	uint32_t count = cur.readU32();
	if (count == 0) return;
	require(cur.readU32() == 0, "expected 0 marker before lines");
	require(count <= cur.remaining() / 24, "line count exceeds file size");
	if (outTraces) outTraces->reserve(outTraces->size() + count);
	for (uint32_t i = 0; i < count; ++i) {
		int32_t net    = cur.readS32();
		uint32_t dcode = cur.readU32();
		require(dcode >= 10 && (dcode - 10) < shapeCount, "line dcode out of range");
		Vec2 start = cur.readVec2();
		Vec2 end   = cur.readVec2();
		if (outTraces) {
			RawTrace t;
			t.p1    = toPoint(start);
			t.p2    = toPoint(end);
			t.width = static_cast<float>(shapeRadii[dcode - 10] * 2.0);
			t.net   = net;
			outTraces->push_back(t);
		}
	}
}

void parseArcs(Cursor &cur, uint32_t shapeCount, const std::vector<double> &shapeRadii, std::vector<RawTrace> *outTraces) {
	uint32_t count = cur.readU32();
	if (count == 0) return;
	require(cur.readU32() == 0, "expected 0 marker before arcs");
	require(count <= cur.remaining() / 28, "arc count exceeds file size");
	static const double kDegToRad = 3.14159265358979323846 / 180.0;
	for (uint32_t i = 0; i < count; ++i) {
		int32_t net    = cur.readS32();
		uint32_t dcode = cur.readU32();
		require(dcode >= 10 && (dcode - 10) < shapeCount, "arc dcode out of range");
		Vec2 center      = cur.readVec2();
		int32_t radius   = cur.readS32();
		float startAngle = cur.readFloat();
		float sweepAngle = cur.readFloat();
		if (outTraces && radius > 0 && std::fabs(sweepAngle) > 0.01f) {
			double cx    = static_cast<double>(center.x) / 100.0;
			double cy    = static_cast<double>(center.y) / 100.0;
			double r     = static_cast<double>(radius) / 100.0;
			float width  = static_cast<float>(shapeRadii[dcode - 10] * 2.0);
			int steps    = static_cast<int>(std::ceil(std::fabs(sweepAngle) / 15.0));
			steps        = std::max(2, std::min(32, steps));
			double a0    = static_cast<double>(startAngle) * kDegToRad;
			double da    = (static_cast<double>(sweepAngle) * kDegToRad) / steps;
			BRDPoint prv(static_cast<int>(std::lround(cx + r * std::cos(a0))),
			             static_cast<int>(std::lround(cy + r * std::sin(a0))));
			for (int s = 1; s <= steps; ++s) {
				double a = a0 + da * s;
				BRDPoint nxt(static_cast<int>(std::lround(cx + r * std::cos(a))),
				             static_cast<int>(std::lround(cy + r * std::sin(a))));
				if (nxt != prv) {
					RawTrace t;
					t.p1    = prv;
					t.p2    = nxt;
					t.width = width;
					t.net   = net;
					outTraces->push_back(t);
					prv = nxt;
				}
			}
		}
	}
}

void skipSurfaces(Cursor &cur) {
	uint32_t count = cur.readU32();
	if (count == 0) return;
	require(cur.readU32() == 2, "expected 2 marker before surfaces");
	require(count <= cur.remaining() / 16, "surface count exceeds file size");
	for (uint32_t i = 0; i < count; ++i) {
		cur.skip(4); // net
		uint32_t edgeCount = cur.readU32();
		require(edgeCount <= cur.remaining() / 8, "surface edge count exceeds file size");
		cur.skip(static_cast<size_t>(edgeCount) * 8);
		cur.skip(4); // lineWidth
		uint32_t voidCount = cur.readU32();
		if (voidCount != 0) {
			require(voidCount <= cur.remaining() / 8, "surface void count exceeds file size");
			for (uint32_t vi = 0; vi < voidCount; ++vi) {
				uint32_t tag = cur.readU32();
				require(tag <= 1, "invalid surface void tag");
				uint32_t vEdges = cur.readU32();
				require(vEdges <= cur.remaining() / 8, "void edge count exceeds file size");
				cur.skip(static_cast<size_t>(vEdges) * 8);
			}
			cur.skip(4); // voidFlags
		}
	}
}

void parseLogicLayer(Cursor &cur, const std::string &layerName, uint32_t layerType, LayerData &out) {
	out.name             = layerName;
	out.layerType        = layerType;
	const bool keepPads  = (layerType == kLayerTop || layerType == kLayerBottom);
	const bool keepTrace = isCopperLayerType(layerType);

	// Shapes (maxDCode is count + 10 when non-zero)
	uint32_t maxDCode = cur.readU32();
	if (maxDCode != 0) {
		require(maxDCode >= 10, "invalid shape dcode count");
		uint32_t shapeCount = maxDCode - 10;
		require(shapeCount <= cur.remaining() / 24, "shape count exceeds file size");

		std::vector<double> shapeRadii;
		if (keepPads || keepTrace) shapeRadii.reserve(shapeCount);

		for (uint32_t i = 0; i < shapeCount; ++i) {
			require(cur.readU32() == 1, "expected 1 marker at start of shape");
			Vec2 size     = cur.readVec2();
			uint32_t type = cur.readU32();
			switch (type) {
				case kShapeRound:
				case kShapeRect:
				case kShapeRoundRect:
					cur.skip(8);
					break;
				case kShapePoly: {
					cur.skip(4);
					cur.skipString();
					cur.skip(16); // bbox min/max
					uint32_t subCount = cur.readU32();
					require(subCount <= cur.remaining() / 4, "poly subobject count exceeds file size");
					for (uint32_t si = 0; si < subCount; ++si) {
						uint32_t subType = cur.readU32();
						if (subType == 2) {
							cur.skip(12); // flags[3]
							uint32_t vCount = cur.readU32();
							require(vCount <= cur.remaining() / 8, "poly vertex count exceeds file size");
							cur.skip(static_cast<size_t>(vCount) * 8);
						} else if (subType == 5) {
							require(cur.readU32() == 1, "invalid poly line param1");
							require(cur.readU32() == 0, "invalid poly line param2");
							require(cur.readU32() == 0, "invalid poly line param3");
							cur.skip(20); // start, end, width
						} else {
							throw std::runtime_error("unrecognized poly subobject type");
						}
					}
					break;
				}
				default:
					throw std::runtime_error("unrecognized shape type");
			}

			if (keepPads || keepTrace) {
				double sx = static_cast<double>(size.x) / 100.0;
				double sy = static_cast<double>(size.y) / 100.0;
				double d  = (sx > 0.0 && sy > 0.0) ? std::min(sx, sy) : std::max(sx, sy);
				shapeRadii.push_back(d > 0.0 ? d / 2.0 : 0.5);
			}
		}

		// Per-layer data ordering flags
		uint32_t orderFlag = cur.readU32();
		require(orderFlag == 1 || orderFlag == 2, "unrecognized layer data order flag");
		require(cur.readU32() == 0, "expected 0 after layer data order flag");
		require(cur.readU32() == 1, "expected 1 after layer data order flag");

		// Pads
		uint32_t padCount = cur.readU32();
		if (padCount != 0) {
			require(cur.readU32() == 2, "expected 2 marker before pads");
			require(padCount <= cur.remaining() / 19, "pad count exceeds file size");
			if (keepPads) out.pads.reserve(padCount);

			for (uint32_t i = 0; i < padCount; ++i) {
				int32_t net     = cur.readS32();
				uint32_t dcode  = cur.readU32();
				Vec2 pos        = cur.readVec2();
				bool isExposed  = cur.readBool8();
				bool isCopper   = cur.readBool8();
				uint8_t tpParam = cur.readU8();
				require(dcode >= 10 && (dcode - 10) < shapeCount, "pad dcode out of range");

				bool hasHole = false;
				if (isCopper) {
					bool isSomething = cur.readBool8();
					if (tpParam == 1) cur.skip(12);
					if (isExposed || isSomething) cur.skip(16); // exposed bbox
					hasHole = cur.readBool8();
					cur.skip(1); // tailParam
					if (hasHole) cur.skip(16); // data7 + size(8) + param(1)
				} else {
					require(!isExposed && tpParam != 1, "unexpected flags on non-copper pad");
				}

				if (keepPads) {
					PadInfo p;
					p.net     = net;
					p.pos     = pos;
					p.radius  = shapeRadii[dcode - 10];
					p.hasHole = hasHole;
					out.pads.push_back(p);
				}
			}
		}

		std::vector<RawTrace> *traceOut = keepTrace ? &out.traces : nullptr;
		parseLines(cur, shapeCount, shapeRadii, traceOut);
		parseArcs(cur, shapeCount, shapeRadii, traceOut);
		skipSurfaces(cur);

		if (orderFlag == 2) {
			cur.skip(16);
			parseLines(cur, shapeCount, shapeRadii, traceOut);
			parseArcs(cur, shapeCount, shapeRadii, traceOut);
			require(cur.readU32() == 0, "expected 0 trailer after extra layer data");
		}
	}

	// Unknown items
	uint32_t unkCount = cur.readU32();
	cur.skip(4); // unkParam
	if (unkCount != 0) {
		require(unkCount <= cur.remaining() / 40, "unknown item count exceeds file size");
		for (uint32_t i = 0; i < unkCount; ++i) {
			cur.skipString();
			cur.skip(32); // pos + 6*s32
			cur.readBool8();
			cur.readBool8();
			cur.readBool8();
			cur.skip(4); // param4
		}
		require(cur.readU32() == 0, "expected 0 after unknown items");
	}
	require(cur.readU32() == 7, "expected 7 marker before testpoints");

	// Testpoints
	uint32_t tpCount = cur.readU32();
	require(tpCount <= cur.remaining() / 42, "testpoint count exceeds file size");
	for (uint32_t i = 0; i < tpCount; ++i) {
		cur.readBool8();
		cur.skip(28); // P1, Handle, P2, P3, Pos, P4
		cur.readBool8();
		cur.skip(12); // P5, P6, N
	}
	require(cur.readU32() == 0, "expected 0 after testpoints");
	require(cur.readU32() == 4, "expected 4 after testpoints");

	auto skipTestPoints2 = [&cur]() {
		uint32_t count = cur.readU32();
		cur.skip(4); // param
		require(count <= cur.remaining() / 54, "testpoint2 count exceeds file size");
		for (uint32_t i = 0; i < count; ++i) {
			cur.skip(36); // P1, Handle, P2, Pos, Pos1, Pos2
			cur.readBool8();
			cur.readBool8();
			cur.readBool8();
			cur.skip(8); // Nail, Param
			cur.readBool8();
			cur.readBool8();
			cur.readBool8();
			cur.skip(4); // N
		}
	};
	skipTestPoints2();
	skipTestPoints2();

	uint32_t seqCount = cur.readU32();
	uint32_t seqParam = cur.readU32();
	require(seqCount <= cur.remaining() / 9, "test sequence count exceeds file size");
	for (uint32_t i = 0; i < seqCount; ++i) {
		cur.skip(8);
		cur.readBool8();
	}
	if (seqParam == 1) {
		require(cur.readU32() == 0 && cur.readU32() == 0 && cur.readU32() == 0, "expected zero trailer after test sequence");
	}
}

void parseThroughLayer(Cursor &cur,
                       bool isOutlineLayer,
                       bool isDrillLayer,
                       std::vector<std::pair<BRDPoint, BRDPoint>> &rawOutline,
                       std::vector<RawVia> &rawVias) {
	require(cur.readU32() == 0 && cur.readU32() == 0, "expected zero header in through layer");
	uint32_t toolCount = cur.readU32();
	if (toolCount == 0) return; // empty through layer (common on Lenovo/LCFC boards)
	toolCount -= 1;
	require(toolCount <= cur.remaining() / 29, "tool count exceeds file size");
	std::vector<float> toolDiameters;
	if (isDrillLayer) toolDiameters.reserve(toolCount);
	for (uint32_t i = 0; i < toolCount; ++i) {
		cur.readBool8();
		cur.readBool8();
		uint32_t toolSize = cur.readU32();
		cur.skip(23); // data5(20) + data3(3)
		if (isDrillLayer) toolDiameters.push_back(static_cast<float>(toolSize) / 100.0f);
	}
	require(cur.readU8() == 0, "expected 0 after through-layer tools");
	uint32_t drillCount = cur.readU32();
	cur.skip(4); // v2
	require(cur.readU32() == 0 && cur.readU32() == 0 && cur.readU32() == 0 && cur.readU32() == 0,
	        "expected zero padding before drills");
	require(drillCount <= cur.remaining() / 17, "drill count exceeds file size");
	for (uint32_t i = 0; i < drillCount; ++i) {
		uint8_t code = cur.readU8();
		if (code == 0x08) {
			int32_t net   = cur.readS32();
			uint32_t tool = cur.readU32();
			Vec2 pos      = cur.readVec2();
			if (isDrillLayer) {
				float radius = 5.0f;
				if (tool >= 1 && tool <= toolDiameters.size() && toolDiameters[tool - 1] > 0.0f) {
					radius = toolDiameters[tool - 1] * 0.5f;
				}
				RawVia v;
				v.pos    = toPoint(pos);
				v.radius = radius;
				v.net    = net;
				rawVias.push_back(v);
			}
		} else if (code == 0x0A || code == 0x0B) {
			cur.skip(8); // net, tool
			Vec2 begin = cur.readVec2();
			Vec2 end   = cur.readVec2();
			cur.skip(4); // zero
			if (isOutlineLayer) {
				rawOutline.emplace_back(toPoint(begin), toPoint(end));
			}
		} else {
			throw std::runtime_error("unrecognized drill code");
		}
	}
}

bool isOutlineName(const std::string &s) {
	if (s.size() != 7) return false;
	static const char kOutline[] = "outline";
	for (size_t i = 0; i < 7; ++i) {
		if (std::tolower(static_cast<unsigned char>(s[i])) != kOutline[i]) return false;
	}
	return true;
}

void skipFixtureData(Cursor &cur) {
	cur.skip(28); // P1 + PX[6]
	cur.readBool8();
	cur.readBool8();
	cur.readBool8();
	uint32_t itemCount = cur.readU32();
	require(itemCount > 0 && itemCount <= cur.remaining(), "invalid fixture item count");
	for (uint32_t i = 0; i < itemCount; ++i) {
		if (cur.readBool8()) cur.skip(28); // size + params[5] + color
	}
	uint32_t boxCount = cur.readU32();
	cur.skip(20); // C1 + V1 + V2
	require(boxCount <= cur.remaining() / 17, "fixture box count exceeds file size");
	cur.skip(static_cast<size_t>(boxCount) * 17); // ProbeBox8
}

void skipProbeRegistry(Cursor &cur) {
	require(cur.readU32() == 0 && cur.readU32() == 0, "expected zero header in probe registry");
	require(cur.readU32() == 4, "expected 4 marker in probe registry");
	cur.skipString();
	cur.skip(4); // defaultSize
	uint32_t packCount = cur.readU32();
	require(packCount > 0 && packCount <= cur.remaining() / 4, "invalid probe pack count");
	for (uint32_t ip = 0; ip < packCount; ++ip) {
		uint32_t probeCount = cur.readU32();
		require(probeCount <= cur.remaining() / 120, "probe count exceeds file size");
		for (uint32_t i = 0; i < probeCount; ++i) {
			cur.readBool8();
			cur.skip(4); // tag
			cur.skipString();
			cur.skip(60); // 15 * u32/s32 header fields
			if (cur.readBool8()) {
				skipFixtureData(cur);
				cur.skip(16); // V3, V4
				uint32_t box2Count = cur.readU32();
				require(box2Count <= cur.remaining() / 12, "probe box2 count exceeds file size");
				for (uint32_t bi = 0; bi < box2Count; ++bi) {
					cur.skip(4); // tag
					uint32_t n1 = cur.readU32();
					require(n1 <= cur.remaining() / 8, "probe box2 point count exceeds file size");
					cur.skip(static_cast<size_t>(n1) * 8);
					uint32_t n2 = cur.readU32();
					require(n2 <= cur.remaining() / 8, "probe box2 point count exceeds file size");
					cur.skip(static_cast<size_t>(n2) * 8);
				}
			}
			cur.skip(4); // tail.tag
			cur.readBool8();
			cur.readBool8();
			cur.readBool8();
			cur.skip(53); // P0(1) + P1..P3(12) + B1(20) + B2(20)
		}
	}
}

void skipFixtureRegistry(Cursor &cur) {
	uint32_t vendorCount = cur.readU32();
	require(vendorCount <= cur.remaining(), "fixture vendor count exceeds file size");
	for (uint32_t i = 0; i < vendorCount; ++i) cur.skipString();
	require(cur.readU32() == 7874, "invalid fixture registry header");
	for (uint32_t i = 0; i < 8; ++i) cur.skipString();
	for (int side = 0; side < 2; ++side) {
		require(cur.readU32() == 3, "invalid fixture setting tag");
		cur.skipString();
		require(cur.readU32() == 0, "invalid fixture setting param");
		uint32_t variantCount = cur.readU32();
		require(variantCount <= cur.remaining() / 3, "fixture variant count exceeds file size");
		for (uint32_t i = 0; i < variantCount; ++i) {
			cur.skipString();
			cur.skipString();
			if (cur.readBool8()) {
				cur.readBool8();
				skipFixtureData(cur);
			}
		}
		cur.skip(8); // workspaceSize
	}
}

void skipPostFixtureBlock(Cursor &cur, uint32_t formatSize1) {
	cur.skip(24); // P1, P2, TopRight(8), P3, P4
	cur.readBool8();
	cur.readBool8();
	cur.skip(18); // P5, P6, P7x[4]
	// Version 21 (e.g. Gigabyte/Landrex) has 4 flags here; version 22 (Lenovo/LCFC) has 6.
	const int flagCount = (formatSize1 <= 21) ? 4 : 6;
	for (int i = 0; i < flagCount; ++i) cur.readBool8();
	cur.skip(18); // P8..P11, P12, P13
}

} // namespace

// Every .tvw begins with a length-prefixed, character-ciphered signature that
// decodes to "Tebo-ictview files.".
bool TVWFile::verifyFormat(const std::vector<char> &buf) {
	static const char sig[] = {
	    0x13, 'O', '9', '5', 'w', '-', '2', '8', 'p', 's', '4', '9', 'm', ' ', '0', '2', 'v', '9', 'o', '.'};
	if (buf.size() < sizeof(sig)) return false;
	return std::memcmp(buf.data(), sig, sizeof(sig)) == 0;
}

const char *TVWFile::intern(const std::string &s) {
	pool_.push_back(s);
	return pool_.back().c_str();
}

TVWFile::TVWFile(std::vector<char> &buf) {
	uint32_t formatSize1 = 0;
	std::string customer;
	try {
		Cursor cur(buf.data(), buf.size());

		// Header: Type, Const1, Customer, Extra1, Date, Const2(u16), Extra2, Size1..3, LayerCount
		std::string type = cur.readString();
		decodeHeaderString(type);
		require(type == "Tebo-ictview files.", "invalid TVW header signature");
		cur.skip(4); // Const1
		customer = cur.readString();
		decodeHeaderString(customer);
		cur.skipString(); // Extra1 (optional vendor/tool tag)
		cur.skipString(); // Date
		cur.skip(2);      // Const2 (u16)
		cur.skipString(); // Extra2 (optional vendor/tool tag)
		formatSize1         = cur.readU32();
		cur.skip(8); // Size2, Size3
		uint32_t layerCount = cur.readU32();
		require(layerCount <= cur.remaining() / 24, "layer count exceeds file size");

		std::vector<LayerData> layers(layerCount);
		std::vector<std::pair<BRDPoint, BRDPoint>> rawOutline;
		std::vector<RawVia> rawVias;
		int topIdx = -1;
		int botIdx = -1;

		for (uint32_t li = 0; li < layerCount; ++li) {
			uint32_t objType = detectObjectType(cur);
			require(objType == kObjLogic || objType == kObjThrough, "unrecognized layer object type");
			require(cur.readU32() == 2 && cur.readU32() == 1, "invalid layer magic");
			std::string layerName = cur.readString();
			std::string initName  = cur.readString();
			cur.skipString(); // InitialPath
			uint32_t layerType = cur.readU32();
			cur.skip(8); // PadColor, LineColor

			if (objType == kObjLogic) {
				parseLogicLayer(cur, layerName, layerType, layers[li]);
				if (layerType == kLayerTop) topIdx = static_cast<int>(li);
				else if (layerType == kLayerBottom) botIdx = static_cast<int>(li);
			} else {
				const bool isOutline = (layerType == kLayerRoul) || isOutlineName(layerName) || isOutlineName(initName);
				const bool isDrill   = (layerType == kLayerDrill);
				parseThroughLayer(cur, isOutline, isDrill, rawOutline, rawVias);
			}
		}

		// Four zero dwords precede the net table.
		require(cur.readU32() == 0 && cur.readU32() == 0 && cur.readU32() == 0 && cur.readU32() == 0,
		        "expected zero padding before net list");

		// Net list
		uint32_t netCount = cur.readU32();
		uint32_t nc2      = cur.readU32();
		require(netCount > 0 && netCount == nc2, "invalid net count");
		require(netCount <= cur.remaining(), "net count exceeds file size");
		std::vector<const char *> netPtrs;
		netPtrs.reserve(netCount);
		for (uint32_t i = 0; i < netCount; ++i) {
			netPtrs.push_back(intern(cur.readString()));
		}

		// Post-netlist probe/fixture sections.
		try {
			skipProbeRegistry(cur);
			skipFixtureRegistry(cur);
			skipPostFixtureBlock(cur, formatSize1);
		} catch (const std::exception &e) {
			if (formatSize1 != 21 && formatSize1 != 22) {
				throw std::runtime_error("unsupported TVW format variant (version " + std::to_string(formatSize1) +
				                         ", customer '" + customer + "'): " + e.what());
			}
			throw;
		}

		// Parts and pins
		uint32_t partCount = cur.readU32();
		cur.skip(4); // unknown header field
		require(partCount <= cur.remaining() / 40, "part count exceeds file size");
		parts.reserve(partCount);

		BRDPoint bmin{INT32_MAX, INT32_MAX};
		BRDPoint bmax{INT32_MIN, INT32_MIN};

		for (uint32_t pi = 0; pi < partCount; ++pi) {
			std::string name = cur.readString();
			Vec2 bboxMin     = cur.readVec2();
			Vec2 bboxMax     = cur.readVec2();
			Vec2 pos         = cur.readVec2();
			cur.skip(12); // angle, decal, type
			require(cur.readU32() == 0, "expected 0 after part type");
			cur.skip(4); // height
			bool hasSerial    = cur.readBool8();
			std::string value = cur.readString();
			cur.skipString(); // toleranceP
			cur.skipString(); // toleranceN
			std::string desc = cur.readString();
			if (hasSerial) {
				cur.skipString(); // serial
				require(cur.readU32() == 0, "expected 0 after part serial");
			}
			uint32_t pinCount1 = cur.readU32();
			uint32_t layer1    = (pinCount1 > 0) ? cur.readU32() : 0;
			require(pinCount1 <= cur.remaining() / 17, "pin count exceeds file size");

			const bool isTop1 = (pinCount1 > 0) && (static_cast<int>(layer1) == topIdx);
			const bool isBot1 = (pinCount1 > 0) && (static_cast<int>(layer1) == botIdx);

			bool hasAddedPart      = false;
			unsigned int partIndex = 0;
			BRDPart bp;
			bp.name      = intern(name);
			bp.part_type = BRDPartType::SMD;
			bp.p1        = toPoint(bboxMin);
			bp.p2        = toPoint(bboxMax);
			if (!value.empty()) bp.mfgcode = std::move(value);
			else if (!desc.empty()) bp.mfgcode = std::move(desc);

			auto readPinGroup = [&](uint32_t count, uint32_t layerIdx, bool isTop, bool isBot) {
				if (!isTop && !isBot) {
					for (uint32_t k = 0; k < count; ++k) {
						require(cur.readU32() == 0, "expected 0 at start of pin");
						cur.skip(4); // handle
						require(cur.readU32() == 0, "expected 0 in pin");
						cur.skip(4); // id
						cur.skipString();
					}
					return;
				}
				if (!hasAddedPart) {
					bp.mounting_side = isTop ? BRDPartMountingSide::Top : BRDPartMountingSide::Bottom;
					partIndex        = static_cast<unsigned int>(parts.size()) + 1;
					hasAddedPart     = true;
				} else if ((isTop && bp.mounting_side == BRDPartMountingSide::Bottom) ||
				           (isBot && bp.mounting_side == BRDPartMountingSide::Top)) {
					bp.mounting_side = BRDPartMountingSide::Both;
				}

				const std::vector<PadInfo> &layerPads = layers[layerIdx].pads;
				for (uint32_t k = 0; k < count; ++k) {
					require(cur.readU32() == 0, "expected 0 at start of pin");
					uint32_t handle = cur.readU32();
					require(cur.readU32() == 0, "expected 0 in pin");
					cur.skip(4); // id
					std::string pinName = cur.readString();

					BRDPin bpin;
					bpin.part = partIndex;
					bpin.side = isTop ? BRDPinSide::Top : BRDPinSide::Bottom;
					bpin.snum = intern(pinName);
					bpin.name = bpin.snum;

					const uint32_t padIdx = handle / 8;
					if (padIdx < layerPads.size()) {
						const PadInfo &pad = layerPads[padIdx];
						bpin.pos           = toPoint(pad.pos);
						if (pad.net >= 0 && static_cast<size_t>(pad.net) < netPtrs.size()) {
							bpin.net = netPtrs[pad.net];
						} else {
							bpin.net = "UNCONNECTED";
						}
						if (pad.hasHole) {
							bp.part_type = BRDPartType::ThroughHole;
						}
						bpin.radius = pad.radius;
					} else {
						bpin.pos = toPoint(pos);
						bpin.net = "UNCONNECTED";
					}

					bmin.x = std::min(bmin.x, bpin.pos.x);
					bmin.y = std::min(bmin.y, bpin.pos.y);
					bmax.x = std::max(bmax.x, bpin.pos.x);
					bmax.y = std::max(bmax.y, bpin.pos.y);
					pins.push_back(bpin);
				}
			};

			if (pinCount1 > 0) {
				readPinGroup(pinCount1, layer1, isTop1, isBot1);
			}

			// Optional second pin group (e.g. double-sided PCIe edge connectors with pins on both top & bottom).
			uint32_t pinCount2 = cur.readU32();
			if (pinCount2 > 0) {
				uint32_t layer2 = cur.readU32();
				require(pinCount2 <= cur.remaining() / 17, "secondary pin count exceeds file size");
				const bool isTop2 = (static_cast<int>(layer2) == topIdx);
				const bool isBot2 = (static_cast<int>(layer2) == botIdx);
				readPinGroup(pinCount2, layer2, isTop2, isBot2);
			}

			if (hasAddedPart) {
				bp.end_of_pins = static_cast<unsigned int>(pins.size());
				parts.push_back(std::move(bp));
			}
		}

		// Keep only outline segments near the populated board area; some files carry
		// stray far-out slots that would blow up the board extents.
		if (!rawOutline.empty() && bmin.x <= bmax.x) {
			const int mx = std::max(2000, (bmax.x - bmin.x) / 2);
			const int my = std::max(2000, (bmax.y - bmin.y) / 2);
			auto inRange = [&](const BRDPoint &p) {
				return p.x >= bmin.x - mx && p.x <= bmax.x + mx && p.y >= bmin.y - my && p.y <= bmax.y + my;
			};
			for (const auto &seg : rawOutline) {
				if (inRange(seg.first) && inRange(seg.second)) {
					outline_segments.push_back(seg);
				}
			}
		}

		// Fallback outline: bounding box around all pins when no usable route layer
		// outline is present.
		if (outline_segments.size() < 3 && bmin.x <= bmax.x) {
			format.push_back({bmin.x, bmin.y});
			format.push_back({bmax.x, bmin.y});
			format.push_back({bmax.x, bmax.y});
			format.push_back({bmin.x, bmax.y});
			format.push_back({bmin.x, bmin.y});
		}

		// Resolve copper layer traces and vias against the net table.
		size_t innerIdx = 0;
		for (const auto &ld : layers) {
			if (!isCopperLayerType(ld.layerType) || ld.traces.empty()) continue;
			BRDCopperLayer cl;
			cl.name      = ld.name.empty() ? ("Layer_" + std::to_string(copper_layers.size())) : ld.name;
			cl.is_top    = (ld.layerType == kLayerTop);
			cl.is_bottom = (ld.layerType == kLayerBottom);
			cl.color     = defaultLayerColor(ld.layerType, innerIdx);
			if (!cl.is_top && !cl.is_bottom) ++innerIdx;
			cl.traces.reserve(ld.traces.size());
			for (const auto &rt : ld.traces) {
				BRDTrace t;
				t.p1    = rt.p1;
				t.p2    = rt.p2;
				t.width = rt.width;
				if (rt.net >= 0 && static_cast<size_t>(rt.net) < netPtrs.size()) {
					t.net = netPtrs[rt.net];
				} else {
					t.net = "UNCONNECTED";
				}
				cl.traces.push_back(t);
			}
			copper_layers.push_back(std::move(cl));
		}

		vias.reserve(rawVias.size());
		for (const auto &rv : rawVias) {
			BRDVia v;
			v.pos    = rv.pos;
			v.radius = rv.radius;
			if (rv.net >= 0 && static_cast<size_t>(rv.net) < netPtrs.size()) {
				v.net = netPtrs[rv.net];
			} else {
				v.net = "UNCONNECTED";
			}
			vias.push_back(v);
		}

		num_parts  = static_cast<unsigned int>(parts.size());
		num_pins   = static_cast<unsigned int>(pins.size());
		num_nails  = static_cast<unsigned int>(nails.size());
		num_format = static_cast<unsigned int>(format.size());
		valid      = num_parts > 0;
		if (!valid) error_msg = "TVW: no parts found on top/bottom layers";
	} catch (const std::exception &e) {
		valid     = false;
		error_msg = std::string("TVW parse error: ") + e.what();
	}
}
