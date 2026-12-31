#include "pipeline.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <zlib.h>

#include <assimp/Importer.hpp>
#include <assimp/scene.h>

#include "body.hpp"
#include "face2d.hpp"
#include "flexi.hpp"
#include "fuse.hpp"
#include "geom.hpp"
#include "head.hpp"
#include "image.hpp"
#include "mesh_ops.hpp"
#include "split.hpp"
#include "text2d.hpp"
#include "trinkets.hpp"

namespace pmo {

namespace {

// Sizes are fractions of head width, so they hold at any import scale.
const double kVoxelSize = 1.0 / 240;  // glasses grid, whatever the fuse resolution
const double kHairCrease = 50;  // degrees: hair folded sharper than this is styled sharp, and kept so
const double kBaseRadius = 0.45;
const double kBaseHeight = 0.05;
const double kBaseSink = 0.025;
const double kBodyThicken = 0.006;
const double kMinLimbRadius = 0.03;
const double kBodySeamWeld = 0.003;
const double kMinIsland = 0.01;
// A keychain loop on a head printed alone: the ring's radius to the middle
// of its tube, and the tube's radius (fractions of the head's width).
const double kLoopRadius = 0.075;
const double kLoopTube = 0.03;
// How far above the chin a head printed alone is cut flat, so it stands
// (a fraction of the head's width).
const double kHeadFlat = 0.03;
// How deep the neck's pin goes into the torso and into the head, at least
// (millimetres at 100% scale).
const double kNeckSocketDepth = 6.0;

struct Part {
	std::string name;
	Mesh mesh;
	Image texture;
};

bool has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

// A head is some tens of units across. Anything out here is a damaged file,
// and would ask for more grid than there is memory.
const double kMaxCoordinate = 1e5;

/** glTF is Y up, these meshes (and the STL) Z up: (x, y, z) -> (x, -z, y). */
V3 toZUp(const V3& p) { return {p.x, -p.z, p.y}; }

Mat4 fromAi(const aiMatrix4x4& a) {
	Mat4 m;
	const float* p = &a.a1;
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++) m.m[i][j] = p[i * 4 + j];
	return m;
}

Image embeddedTexture(const aiScene* scene, const aiMaterial* mat) {
	Image img;
	aiString path;
	if (mat->GetTexture(aiTextureType_BASE_COLOR, 0, &path) != AI_SUCCESS &&
	    mat->GetTexture(aiTextureType_DIFFUSE, 0, &path) != AI_SUCCESS)
		return img;
	const aiTexture* tex = scene->GetEmbeddedTexture(path.C_Str());
	if (!tex) return img;
	if (tex->mHeight == 0) {
		img.load(reinterpret_cast<const uint8_t*>(tex->pcData), tex->mWidth);
	} else {
		std::vector<uint8_t> rgba(size_t(tex->mWidth) * tex->mHeight * 4);
		for (size_t i = 0; i < size_t(tex->mWidth) * tex->mHeight; i++) {
			rgba[i * 4] = tex->pcData[i].r;
			rgba[i * 4 + 1] = tex->pcData[i].g;
			rgba[i * 4 + 2] = tex->pcData[i].b;
			rgba[i * 4 + 3] = tex->pcData[i].a;
		}
		img.setPixels(tex->mWidth, tex->mHeight, std::move(rgba));
	}
	return img;
}

std::vector<Part> loadHead(Bytes glb) {
	Assimp::Importer importer;
	const aiScene* scene = importer.ReadFileFromMemory(glb.data, glb.size, 0, "glb");
	if (!scene || !scene->mRootNode) throw std::runtime_error(std::string("head: ") + importer.GetErrorString());

	std::vector<Mat4> world(scene->mNumMeshes);
	std::vector<char> placed(scene->mNumMeshes, 0);
	std::function<void(const aiNode*, const Mat4&)> walk = [&](const aiNode* n, const Mat4& parent) {
		Mat4 w = parent * fromAi(n->mTransformation);
		for (unsigned i = 0; i < n->mNumMeshes; i++)
			if (!placed[n->mMeshes[i]]) {
				world[n->mMeshes[i]] = w;
				placed[n->mMeshes[i]] = 1;
			}
		for (unsigned i = 0; i < n->mNumChildren; i++) walk(n->mChildren[i], w);
	};
	walk(scene->mRootNode, Mat4());

	std::vector<Part> parts;
	for (unsigned mi = 0; mi < scene->mNumMeshes; mi++) {
		const aiMesh* am = scene->mMeshes[mi];
		Part part;
		part.name = am->mName.C_Str();
		Mesh& m = part.mesh;
		m.v.resize(am->mNumVertices);
		for (unsigned i = 0; i < am->mNumVertices; i++) {
			const aiVector3D& p = am->mVertices[i];
			const V3 q = toZUp(world[mi].point(V3(p.x, p.y, p.z)));
			// Written so that a NaN fails too.
			if (!(std::fabs(q.x) <= kMaxCoordinate && std::fabs(q.y) <= kMaxCoordinate && std::fabs(q.z) <= kMaxCoordinate))
				throw std::runtime_error("head: the GLB is damaged (a point is out of range)");
			m.v[i] = q;
		}
		bool uv = am->HasTextureCoords(0);
		for (unsigned f = 0; f < am->mNumFaces; f++) {
			const aiFace& face = am->mFaces[f];
			if (face.mNumIndices != 3) continue;
			for (int k = 0; k < 3; k++)
				if (face.mIndices[k] >= am->mNumVertices)
					throw std::runtime_error("head: the GLB is damaged (a face uses a missing point)");
			m.f.push_back({(int)face.mIndices[0], (int)face.mIndices[1], (int)face.mIndices[2]});
			if (uv) {
				std::array<V2, 3> c;
				for (int k = 0; k < 3; k++) {
					const aiVector3D& t = am->mTextureCoords[0][face.mIndices[k]];
					c[k] = {std::isfinite(t.x) ? t.x : 0, std::isfinite(t.y) ? t.y : 0};  // assimp flips V, so it runs up
				}
				m.uv.push_back(c);
			}
		}
		if (am->mMaterialIndex < scene->mNumMaterials)
			part.texture = embeddedTexture(scene, scene->mMaterials[am->mMaterialIndex]);
		parts.push_back(std::move(part));
	}
	return parts;
}

/** A ring on top of the head for a keychain: a torus in the XZ plane (the
 *  hole runs front to back), sunk into the head's highest point. */
Mesh keychainLoop(const Mesh& head, double unit) {
	const double tube = kLoopTube * unit, R = kLoopRadius * unit;
	// The top of the head, near the middle: the highest point within a
	// tenth of the head's width of the centre line.
	V3 lo, hi;
	head.bounds(lo, hi);
	const double xc = (lo.x + hi.x) / 2;
	V3 top(xc, (lo.y + hi.y) / 2, lo.z);
	for (const V3& p : head.v)
		if (std::fabs(p.x - xc) < 0.1 * unit && p.z > top.z) top = p;
	const V3 c(xc, top.y, top.z + R - tube);
	const int seg = 64, ring = 24;
	Mesh m;
	for (int i = 0; i < seg; i++) {
		const double a = 2 * M_PI * i / seg;
		for (int j = 0; j < ring; j++) {
			const double b = 2 * M_PI * j / ring, r = R + tube * std::cos(b);
			m.v.push_back({c.x + r * std::cos(a), c.y + tube * std::sin(b), c.z + r * std::sin(a)});
		}
	}
	for (int i = 0; i < seg; i++)
		for (int j = 0; j < ring; j++) {
			const int i1 = (i + 1) % seg, j1 = (j + 1) % ring;
			const int a = i * ring + j, b = i1 * ring + j, c2 = i1 * ring + j1, d = i * ring + j1;
			m.f.push_back({a, c2, b});
			m.f.push_back({a, d, c2});
		}
	return m;
}

/** A disc under the feet, so a top-heavy Mii prints upright and stays standing. */
Mesh makeBase(const std::vector<Mesh>& pieces, double unit) {
	double zmin = 1e300;
	for (const Mesh& m : pieces)
		for (const V3& p : m.v) zmin = std::min(zmin, p.z);
	double cx = 0, cy = 0;
	size_t n = 0;
	for (const Mesh& m : pieces)
		for (const V3& p : m.v)
			if (p.z < zmin + unit * 0.05) {
				cx += p.x;
				cy += p.y;
				n++;
			}
	cx /= double(std::max<size_t>(n, 1));
	cy /= double(std::max<size_t>(n, 1));
	const double radius = unit * kBaseRadius, height = unit * kBaseHeight;
	const double zc = zmin + unit * kBaseSink - height / 2;
	const int seg = 128;
	Mesh base;
	// Slight taper hides elephant's foot on the first layers.
	for (int ring = 0; ring < 2; ring++) {
		double r = ring ? radius * 0.95 : radius, z = zc + (ring ? height / 2 : -height / 2);
		for (int i = 0; i < seg; i++) {
			double phi = 2 * M_PI * i / seg;
			base.v.push_back({cx + r * std::sin(phi), cy + r * std::cos(phi), z});
		}
	}
	int bottom = (int)base.v.size(), top = bottom + 1;
	base.v.push_back({cx, cy, zc - height / 2});
	base.v.push_back({cx, cy, zc + height / 2});
	for (int i = 0; i < seg; i++) {
		int j = (i + 1) % seg;
		// The ring runs clockwise seen from above; faces point outward.
		base.f.push_back({i, seg + j, j});
		base.f.push_back({i, seg + i, seg + j});
		base.f.push_back({bottom, i, j});
		base.f.push_back({top, seg + j, seg + i});
	}
	return base;
}

/** Sand the voxel steps off a fused piece and drop loose specks, leaving
 *  its sockets as they are. Returns which vertices are on a socket. */
std::vector<char> finishPiece(Mesh& solid, const std::vector<Socket>& sockets, double voxel) {
	auto onSocket = [&](const Mesh& m) {
		std::vector<char> on(m.v.size(), 0);
		for (size_t i = 0; i < m.v.size(); i++)
			for (const Socket& s : sockets)
				if (std::fabs(s.distance(m.v[i])) < 0.75 * voxel) on[i] = 1;
		return on;
	};
	std::vector<char> free = onSocket(solid);
	for (char& c : free) c = !c;
	smooth(solid, 0.5, 2, &free);
	dropSpecks(solid, kMinIsland);
	return onSocket(solid);
}

/** The figure as pieces that snap together with pins: the head, each arm
 *  from the armhole, the torso with a short neck, and the legs from just
 *  below the shirt or skirt (with the base, if any), laid out for printing
 *  with their pins. The head and arms are made first; the torso and legs
 *  then keep clear of the way they slide in. */
Mesh splitFigure(std::vector<Mesh>& headParts, Mesh& body, const Body& skeleton, double unit, const Options& o,
                 const std::function<void(const std::string&)>& log, const std::function<void(const char*)>& tick) {
	char buf[256];
	const double vph = (std::isfinite(o.voxelsPerHead) && o.voxelsPerHead > 0) ? o.voxelsPerHead : 240.0;
	const double voxel = unit / vph;
	// The printer's fit, within reason: from pins that need a mallet to ones
	// that slip out on a printer that prints holes much too small.
	const double loosen = std::clamp(o.fit, -0.2, 0.5);
	PinFit fit;
	fit.clearance = std::max(0.0, fit.clearance + loosen);
	const double clearance = std::max(0.05, 0.15 + loosen);  // between pieces that slide past each other
	if (loosen != 0) {
		std::snprintf(buf, sizeof buf, "Fit: %.2f %s around pins and between pieces", std::fabs(loosen),
		              loosen > 0 ? "more room" : "less room");
		log(buf);
	}
	auto joint = [&](const char* name) { return toZUp(skeleton.jointInHeadFrame(name)); };
	auto tagged = [](int want) { return [want](int t) { return t == want; }; };
	auto none = [](int, const V3&) { return false; };
	auto verticesTagged = [&](const Mesh& m, int want) {
		std::vector<char> on(m.v.size(), 0);
		for (size_t f = 0; f < m.f.size(); f++)
			if (faceTag(m, int(f)) == want)
				for (int k : m.f[f]) on[k] = 1;
		return on;
	};

	struct Joint {
		const char* name;
		V3 point, normal;  // normal points into the piece that slides on
		double gap = 0;    // between the two pieces' faces at the joint
		std::vector<Outline> outlines;
		std::vector<PinSpot> spots;
		std::vector<Socket> on, off;  // per spot: the socket in the fixed piece and in the one that slides on
	};
	enum { kArmL, kArmR, kNeck, kHips };
	std::vector<Joint> joints(4);

	// Arms: square to the upper arm, just where it comes free of the body:
	// the first cut, going out from the shoulder, that takes nothing far
	// from the arm's bones.
	Mesh arms[2];
	for (int side = 0; side < 2; side++) {
		const int tag = side ? kTagArmR : kTagArmL;
		Joint& j = joints[side ? kArmR : kArmL];
		j.name = side ? "right shoulder" : "left shoulder";
		const V3 shoulder = joint(side ? "arm_r1" : "arm_l1"), elbow = joint(side ? "arm_r2" : "arm_l2"),
		         wrist = joint(side ? "wrist_r" : "wrist_l");
		const V3 axis = normalized(elbow - shoulder);
		auto fromBones = [&](const V3& p) {
			double best = 1e300;
			for (auto [a, b] : {std::pair<V3, V3>{shoulder, elbow}, {elbow, wrist}}) {
				V3 ab = b - a;
				double t = std::clamp(dot(p - a, ab) / std::max(dot(ab, ab), 1e-12), 0.0, 1.0);
				best = std::min(best, length(p - (a + ab * t)));
			}
			return best;
		};
		// The arm's own faces are within its thickness of its bones (the hand
		// a little past the wrist); a cut that leaks takes body far beyond.
		std::vector<char> armFaces = verticesTagged(body, tag);
		double thick = 0;
		for (size_t i = 0; i < body.v.size(); i++)
			if (armFaces[i]) thick = std::max(thick, fromBones(body.v[i]));
		const double reach = std::max(0.12 * unit, 1.5 * thick);
		auto leak = [&](int t, const V3& c) {
			if (t == kTagLegs || t == kTagNeck || t == (side ? kTagArmL : kTagArmR)) return true;
			return fromBones(c) > reach;
		};
		j.normal = axis;
		// Where the arm comes free: the first cut going down the arm.
		double free = -1;
		for (double at = 0.02 * unit; at < 0.25 * unit && free < 0; at += 0.005 * unit) {
			Mesh rest = body, arm;
			std::vector<Outline> outlines;
			if (cutOff(rest, shoulder + axis * at, axis, tagged(tag), leak, arm, outlines)) free = at;
		}
		if (free < 0) throw std::runtime_error("split: could not cut off an arm");
		// The pin runs up the arm into the shoulder. A little further down
		// the arm the shoulder may hold a thicker one; take the cut that
		// takes the thickest pin as deep as it should go.
		const V3 e1 = normalized(cross(axis, std::fabs(axis.x) < 0.9 ? V3(1, 0, 0) : V3(0, 1, 0))), e2 = cross(axis, e1);
		auto roomAlong = [&](const BVH& bvh, const V3& mouth, const V3& dir, double r) {
			auto depth = [&](const V3& o) {
				double t = 0;
				return bvh.raycast(o + dir * 0.01, dir, 50.0, t) ? t : 50.0;
			};
			const double wall = Socket::wallFor(r);
			double room = depth(mouth) - r - wall;
			for (int q = 0; q < 8; q++)
				room = std::min(room, depth(mouth + (e1 * std::cos(q * M_PI / 4) + e2 * std::sin(q * M_PI / 4)) * (r + wall)) - wall);
			return room;
		};
		double bestScore = -1e300;
		Mesh rest;
		for (int k = 0; k <= 12; k++) {
			double at = free + 0.5 * k;
			Mesh candidate = body, arm;
			std::vector<Outline> outlines;
			if (!cutOff(candidate, shoulder + axis * at, axis, tagged(tag), leak, arm, outlines) || outlines.empty()) continue;
			auto spots = pinSpots(outlines[0], axis, 1.6, 5.0, false, fit.clearance);
			if (spots.empty()) continue;
			PinSpot spot = spots[0];
			BVH inTorso(candidate), inArm(arm);
			// The thickest pin both sides take deep enough; failing that, how
			// close the thinnest comes.
			double score = -1;
			for (double r = spot.diameter / 2 + fit.clearance; r >= 0.8 + fit.clearance - 1e-9; r -= 0.1) {
				double room = std::min(roomAlong(inTorso, spot.centre, -axis, r), roomAlong(inArm, spot.centre, axis, r));
				double want = Socket::goodDepth(r);
				if (room >= want) {
					score = r;
					break;
				}
				score = std::max(score, room / want - 1);
			}
			if (score > bestScore + 0.05) {
				bestScore = score;
				rest = std::move(candidate);
				arms[side] = std::move(arm);
				j.outlines = std::move(outlines);
				j.point = shoulder + axis * at;
			}
		}
		if (rest.f.empty()) throw std::runtime_error("split: could not cut off an arm");
		const double at = dot(j.point - shoulder, axis);
		body = std::move(rest);
		std::snprintf(buf, sizeof buf, "%s: cut %.2f down the arm", j.name, at);
		log(buf);
	}

	// Neck: the torso keeps it up into the head, which has a hole for it,
	// as a minifigure's head sits on its neck.
	{
		Joint& j = joints[kNeck];
		j.name = "neck";
		std::vector<char> top = verticesTagged(body, kTagNeck);
		double cx = 0, cy = 0, n = 0, neckTop = -1e300;
		for (size_t i = 0; i < body.v.size(); i++)
			if (top[i]) {
				cx += body.v[i].x;
				cy += body.v[i].y;
				n++;
				neckTop = std::max(neckTop, body.v[i].z);
			}
		if (!n) throw std::runtime_error("split: the body has no neck");
		cx /= n;
		cy /= n;
		double radius = 0;
		for (size_t i = 0; i < body.v.size(); i++)
			if (top[i]) radius = std::max(radius, std::hypot(body.v[i].x - cx, body.v[i].y - cy));
		double headBottom = 1e300;
		for (const V3& p : headParts[0].v)
			if (std::hypot(p.x - cx, p.y - cy) < 1.3 * radius) headBottom = std::min(headBottom, p.z);
		if (headBottom > 1e299) headBottom = neckTop;
		double z = headBottom + std::min(0.5 * std::max(neckTop - headBottom, 0.0), 0.06 * unit);
		j.point = V3(cx, cy, z);
		j.normal = V3(0, 0, 1);
		j.gap = clearance;
		Mesh inside;  // the top of the neck, hidden in the head: not needed
		if (!cutOff(body, j.point, j.normal, tagged(kTagNeck),
		            [](int t, const V3&) { return t != kTagNeck && t != kTagTorso && t != kTagCap; }, inside, j.outlines))
			throw std::runtime_error("split: could not cut the neck");
		std::snprintf(buf, sizeof buf, "Neck: into the head (from %.2f) up to %.2f", headBottom, z);
		log(buf);
	}

	// Hips: just below the shirt or skirt, where the legs come out.
	Mesh legs;
	{
		Joint& j = joints[kHips];
		j.name = "hips";
		std::vector<char> torso = verticesTagged(body, kTagTorso);
		double hem = 1e300;
		for (size_t i = 0; i < body.v.size(); i++)
			if (torso[i]) hem = std::min(hem, body.v[i].z);
		if (hem > 1e299) throw std::runtime_error("split: the body has no torso");
		j.point = V3(0, 0, hem - 0.01 * unit);
		j.normal = V3(0, 0, -1);
		if (!cutOff(body, j.point, j.normal, tagged(kTagLegs), none, legs, j.outlines))
			throw std::runtime_error("split: could not cut off the legs");
	}
	tick("split body");

	// Each piece on its grid, before any socket is cut, so each pin can be
	// sized and aimed with both pieces it joins in view.
	Mesh base;
	if (o.base) base = makeBase({legs}, unit);
	std::vector<const Mesh*> headInputs;
	for (const Mesh& m : headParts) headInputs.push_back(&m);
	std::vector<const Mesh*> legInputs{&legs};
	if (o.base) legInputs.push_back(&base);
	enum { kHead, kLeftArm, kRightArm, kTorso, kLegs };
	const char* names[5] = {"Head", "Left arm", "Right arm", "Torso", "Legs"};
	std::vector<Voxels> grids;
	grids.push_back(voxelize(headInputs, voxel, log, 1));
	grids.push_back(voxelize({&arms[0]}, voxel, log));
	grids.push_back(voxelize({&arms[1]}, voxel, log));
	grids.push_back(voxelize({&body}, voxel, log));
	grids.push_back(voxelize(legInputs, voxel, log));
	tick("voxelize");

	// Pins: as thick as the cross-section and both pieces allow, going in
	// as deep as holds them firmly.
	const int moving[4] = {kLeftArm, kRightArm, kHead, kLegs};
	for (int ji = 0; ji < 4; ji++) {
		Joint& j = joints[ji];
		const Voxels &on = grids[kTorso], &off = grids[moving[ji]];
		std::vector<V3> axes{j.normal};
		for (const Outline& ol : j.outlines)
			// Legs coming out as one (a pelvis) take two pins, so they cannot
			// turn, even on a tiny Mii.
			for (const PinSpot& sp : pinSpots(ol, j.normal, 2.0, 5.0, ji == kHips && j.outlines.size() == 1,
			                                  fit.clearance)) {
				double bestScore = -1, bestR = 0, bestOn = 0, bestOff = 0;
				V3 bestAxis = j.normal;
				// Hips carry the figure: no thinner than 2 mm. A thin neck or
				// arm may go down to 1.6 mm to keep a wall around its socket.
				const double thinnest = ji == kHips ? 2.0 : 1.6;
				for (double r = sp.diameter / 2 + fit.clearance; r >= thinnest / 2 + fit.clearance - 1e-9; r -= 0.1) {
					double want = Socket::goodDepth(r);
					for (const V3& a : axes) {
						double dOn = on.room(sp.centre, -a, r, want, j.normal);
						double dOff = off.room(sp.centre + j.normal * j.gap, a, r, want, -j.normal);
						double score = std::min(dOn, dOff) / want;
						if (score > bestScore + 1e-6) {
							bestScore = score;
							bestR = r;
							bestAxis = a;
							bestOn = dOn;
							bestOff = dOff;
						}
					}
					if (bestScore >= 1) break;  // the thickest that goes deep enough
				}
				if (ji == kNeck) {
					// A thin neck pin goes deeper than its thickness asks, as far
					// as there is room (the head is big and the neck runs on down
					// into the chest), so a tiny Mii keeps its head on.
					const double deep = std::max(Socket::goodDepth(bestR), kNeckSocketDepth);
					bestOn = on.room(sp.centre, -bestAxis, bestR, deep, j.normal);
					bestOff = off.room(sp.centre + j.normal * j.gap, bestAxis, bestR, deep, -j.normal);
				}
				j.spots.push_back({sp.centre, 2 * (bestR - fit.clearance)});
				for (int side = 0; side < 2; side++) {
					Socket k;
					k.mouth = sp.centre + j.normal * (side ? j.gap : 0.0);
					k.axis = side ? bestAxis : -bestAxis;
					k.radius = bestR;
					k.depth = std::max(side ? bestOff : bestOn, 1.5);
					(side ? j.off : j.on).push_back(k);
				}
			}
	}

	// Pins that do the same job come out the same, so any of them fits:
	// both shoulders, and both hips.
	auto matchPins = [&](std::initializer_list<int> which) {
		double r = 1e300;
		for (int ji : which)
			for (const Socket& k : joints[ji].on) r = std::min(r, k.radius);
		for (int ji : which) {
			Joint& j = joints[ji];
			for (size_t s = 0; s < j.spots.size(); s++) {
				if (j.on[s].radius == r) continue;
				double want = Socket::goodDepth(r);
				j.on[s].radius = j.off[s].radius = r;
				j.on[s].depth = std::max(grids[kTorso].room(j.on[s].mouth, j.on[s].axis, r, want, j.normal), 1.5);
				j.off[s].depth = std::max(grids[moving[ji]].room(j.off[s].mouth, j.off[s].axis, r, want, -j.normal), 1.5);
				j.spots[s].diameter = 2 * (r - fit.clearance);
			}
		}
	};
	matchPins({kArmL, kArmR});
	matchPins({kHips});

	struct Piece {
		Mesh mesh;
		std::vector<Socket> sockets;
	};
	std::vector<Piece> pieces(5);
	auto contourPiece = [&](int index, std::vector<Socket> sockets, const std::vector<Carve>& carves, Field* field) {
		FuseExtras extras;
		extras.sockets = &sockets;
		extras.carves = carves;
		extras.field = field;
		pieces[index].mesh = contour(grids[index], log, extras);
		pieces[index].sockets = sockets;
		grids[index] = Voxels();
		std::snprintf(buf, sizeof buf, "%s: %zu triangles", names[index], pieces[index].mesh.f.size());
		log(buf);
	};

	// The head, with a hole for the neck the shape the neck is where the
	// head starts, and a little roomier.
	Field headField, armField[2];
	{
		Joint& j = joints[kNeck];
		std::vector<Outline> rings = slice(body, V3(j.point.x, j.point.y, j.point.z - 0.06 * unit), V3(0, 0, 1));
		Field neckField;
		double best = 1e300;
		for (const Outline& ol : rings) {
			double r = 0;  // the ring around the neck: the one nearest its middle
			for (const V3& q : ol) r += std::hypot(q.x - j.point.x, q.y - j.point.y);
			r /= double(ol.size());
			if (r < best) {
				best = r;
				neckField = prismField(ol, j.point.z - 0.12 * unit, j.point.z, voxel);
			}
		}
		std::vector<Carve> carves;
		if (!neckField.empty()) {
			Carve c;
			c.other = &neckField;
			c.dir = V3(0, 0, -1);
			c.travel = 0;
			c.clearance = clearance;
			carves.push_back(c);
		}
		contourPiece(kHead, j.off, carves, &headField);
		tick("fuse head");
	}
	contourPiece(kLeftArm, joints[kArmL].off, {}, &armField[0]);
	contourPiece(kRightArm, joints[kArmR].off, {}, &armField[1]);
	tick("fuse arms");
	// The torso and legs give way to the head and arms on their way in.
	auto carveFor = [&](const Joint& j, const Field& field, bool spareJoint) {
		Carve c;
		c.other = &field;
		c.dir = j.off.empty() ? -j.normal : -j.off[0].axis;
		double deepest = 0, widest = 0;
		for (const Socket& k : j.off) deepest = std::max(deepest, k.depth);
		for (const Outline& ol : j.outlines)
			for (const V3& q : ol) widest = std::max(widest, length(q - j.point));
		c.travel = deepest + 1.0;
		c.clearance = clearance;
		if (spareJoint) {
			c.jointPoint = j.point;
			c.jointNormal = j.normal;
			c.jointRadius = widest + clearance + 2 * voxel;
			c.jointSlab = clearance + 2 * voxel;
		}
		return c;
	};
	{
		std::vector<Socket> sockets;
		for (int k : {kNeck, kArmL, kArmR, kHips}) sockets.insert(sockets.end(), joints[k].on.begin(), joints[k].on.end());
		contourPiece(kTorso, sockets,
		             {carveFor(joints[kNeck], headField, false), carveFor(joints[kArmL], armField[0], true),
		              carveFor(joints[kArmR], armField[1], true)},
		             nullptr);
		tick("fuse torso");
	}
	headField = Field();
	contourPiece(kLegs, joints[kHips].off,
	             {carveFor(joints[kArmL], armField[0], false), carveFor(joints[kArmR], armField[1], false)}, nullptr);
	armField[0] = armField[1] = Field();
	tick("fuse legs");

	// Sand, then share the triangle budget out by size.
	std::vector<std::vector<char>> locked;
	size_t total = 0;
	for (Piece& p : pieces) {
		locked.push_back(finishPiece(p.mesh, p.sockets, voxel));
		total += p.mesh.f.size();
	}
	tick("sand");
	for (size_t i = 0; i < pieces.size(); i++) {
		size_t budget = total > o.maxTriangles ? size_t(double(o.maxTriangles) * pieces[i].mesh.f.size() / total)
		                                       : pieces[i].mesh.f.size();
		simplify(pieces[i].mesh, budget, voxel * 0.25, &locked[i]);
	}
	tick("tidy");

	// Every piece prints standing as it stands in the figure; the pins lie
	// on their flats.
	std::vector<Mesh> out;
	for (Piece& p : pieces) out.push_back(std::move(p.mesh));
	for (const Joint& j : joints)
		for (size_t s = 0; s < j.spots.size(); s++) {
			double diameter = j.spots[s].diameter;
			double length = j.on[s].depth + j.off[s].depth + j.gap - 2 * fit.endGap;
			out.push_back(makePin(diameter, length, fit));
			std::snprintf(buf, sizeof buf, "Pin for the %s: %.2f mm thick, %.2f long (sockets %.2f across, %.2f and %.2f deep)",
			              j.name, diameter, length, 2 * j.on[s].radius, j.on[s].depth, j.off[s].depth);
			log(buf);
		}
	if (o.assembled) {
		// For checking: every piece where it goes, the pins in their sockets.
		Mesh all;
		for (size_t i = 0; i < 5; i++) all.append(out[i]);
		size_t pin = 5;
		for (const Joint& j : joints)
			for (size_t s = 0; s < j.spots.size(); s++, pin++) {
				Mesh& m = out[pin];
				V3 a = j.off[s].axis, start = j.on[s].mouth - a * (j.on[s].depth - fit.endGap);
				V3 x(1, 0, 0), k = cross(x, a);
				double c = dot(x, a), sn = length(k);
				double flat = 0.84 * j.spots[s].diameter / 2;
				for (V3& p : m.v) {
					V3 q(p.x, p.y, p.z - flat);
					if (sn > 1e-9) {
						V3 u = k / sn;  // Rodrigues
						q = q * c + cross(u, q) * sn + u * (dot(u, q) * (1 - c));
					} else if (c < 0) {
						// Antiparallel to +X: rotate 180 degrees around Z.
						q = V3(-q.x, -q.y, q.z);
					}
					p = start + q;
				}
				all.append(m);
			}
		return all;
	}
	Mesh all = layOut(out, 6.0, 180.0);
	std::snprintf(buf, sizeof buf, "Printable: %zu pieces and pins, %zu faces, %d non-manifold edges", out.size(),
	              all.f.size(), countNonManifoldEdges(all));
	log(buf);
	return all;
}

/** A solid of revolution about a vertical axis through (x, y): the
 *  profile runs (radius, z) from the axis at the bottom to the axis at
 *  the top. */
Mesh lathe(const std::vector<std::pair<double, double>>& profile, double x, double y, int segments) {
	Mesh m;
	const int n = (int)profile.size();
	for (int k = 1; k < n - 1; k++)
		for (int s = 0; s < segments; s++) {
			double a = 2 * M_PI * s / segments;
			m.v.push_back({x + profile[k].first * std::cos(a), y + profile[k].first * std::sin(a), profile[k].second});
		}
	const int bottom = (int)m.v.size(), top = bottom + 1;
	m.v.push_back({x, y, profile.front().second});
	m.v.push_back({x, y, profile.back().second});
	auto at = [&](int ring, int s) { return ring * segments + (s % segments); };
	for (int s = 0; s < segments; s++) {
		m.f.push_back({bottom, at(0, s + 1), at(0, s)});
		m.f.push_back({top, at(n - 3, s), at(n - 3, s + 1)});
		for (int ring = 0; ring + 1 < n - 2; ring++) {
			m.f.push_back({at(ring, s), at(ring, s + 1), at(ring + 1, s + 1)});
			m.f.push_back({at(ring, s), at(ring + 1, s + 1), at(ring + 1, s)});
		}
	}
	return m;
}

/** Sand and tidy a fused piece, leaving what is within half a voxel or so
 *  of a cut (an exact hollow) as it is. */
void finishWithCuts(Mesh& solid, const std::vector<Cut>& cuts, double voxel, size_t maxTriangles) {
	auto onCut = [&](const Mesh& m) {
		std::vector<char> on(m.v.size(), 0);
		for (size_t i = 0; i < m.v.size(); i++)
			for (const Cut& c : cuts)
				if (std::fabs(c.distance(m.v[i])) < 0.75 * voxel) on[i] = 1;
		return on;
	};
	std::vector<char> free = onCut(solid);
	for (char& c : free) c = !c;
	smooth(solid, 0.5, 2, &free);
	dropSpecks(solid, kMinIsland);
	std::vector<char> locked = onCut(solid);
	simplify(solid, maxTriangles, voxel * 0.25, &locked);
}

/** A bobblehead that prints in place: the head hangs on a knob at the top
 *  of a post that comes up out of the neck, inside a hollow in the head
 *  with room all round. The knob sits above the head's centre of mass, so
 *  the head hangs upright and rocks when tapped; the hollow narrows under
 *  the knob, so the head never comes off. Every overhang inside is steep
 *  enough to print without support. */
Mesh bobblehead(std::vector<Mesh>& headParts, Mesh& body, double unit, const Options& o,
                const std::function<void(const std::string&)>& log, const std::function<void(const char*)>& tick,
                double& dropped) {
	char buf[256];
	const double vph = (std::isfinite(o.voxelsPerHead) && o.voxelsPerHead > 0) ? o.voxelsPerHead : 240.0;
	const double voxel = unit / vph;
	const double loosen = std::clamp(o.fit, -0.2, 0.5);
	const double c = std::max(0.25, 0.45 + loosen);  // room all round the knob and post
	const double rp = std::clamp(0.06 * unit, 1.6, 3.4), rb = rp + 1.3;
	const double alpha = 40 * M_PI / 180;  // overhangs inside: no flatter than this from upright
	const double flare = 6 * M_PI / 180;   // the hollow widens going down, so the head can rock

	// The neck, which the post replaces.
	std::vector<char> neck(body.v.size(), 0);
	for (size_t f = 0; f < body.f.size(); f++)
		if (faceTag(body, int(f)) == kTagNeck)
			for (int k : body.f[f]) neck[k] = 1;
	double cx = 0, cy = 0, n = 0, neckBase = 1e300;
	for (size_t i = 0; i < body.v.size(); i++)
		if (neck[i]) {
			cx += body.v[i].x;
			cy += body.v[i].y;
			n++;
			neckBase = std::min(neckBase, body.v[i].z);
		}
	if (!n) throw std::runtime_error("bobblehead: the body has no neck");
	cx /= n;
	cy /= n;
	double neckRadius = 0;
	for (size_t i = 0; i < body.v.size(); i++)
		if (neck[i]) neckRadius = std::max(neckRadius, std::hypot(body.v[i].x - cx, body.v[i].y - cy));
	double headBottom = 1e300;
	for (const V3& p : headParts[0].v)
		if (std::hypot(p.x - cx, p.y - cy) < 1.3 * neckRadius) headBottom = std::min(headBottom, p.z);
	if (headBottom > 1e299) headBottom = neckBase;

	// Lift the head clear of the shoulders, as little as it can be: the head
	// sits down in the collar, so round the neck the collar is sunk to clear
	// it instead (below), and the neck stays short like a bobblehead's.
	const double reachOut = 1.6 * neckRadius;
	// Room for the head to rock before it touches the body: clearOfBody out
	// at its edge, less near the post, where rocking barely moves it.
	const double clearOfBody = std::max(2.5, 0.04 * unit), rockTan = std::tan(8 * M_PI / 180);
	auto roomAt = [=](double x, double y) { return std::min(clearOfBody, 1.0 + std::hypot(x - cx, y - cy) * rockTan); };
	Mesh torso = body;
	keepFaces(torso, [&](int f) {
		if (faceTag(torso, f) == kTagNeck || faceTag(torso, f) == kTagCap) return false;
		for (int k : torso.f[f])
			if (std::hypot(torso.v[k].x - cx, torso.v[k].y - cy) >= reachOut) return true;
		return false;  // in the collar, which is cut to fit the head
	});
	compact(torso);
	BVH torsoBVH(torso);
	double lift = 0;
	for (int it = 0; it < 8; it++) {
		double need = 0;
		for (const Mesh& m : headParts) {
			size_t step = std::max<size_t>(1, m.v.size() / 20000);
			for (size_t i = 0; i < m.v.size(); i++) {
				// Every point round the collar, where the chin comes closest.
				if (i % step && std::hypot(m.v[i].x - cx, m.v[i].y - cy) > reachOut + 2 * clearOfBody) continue;
				V3 p = m.v[i] + V3(0, 0, lift);
				need = std::max(need, roomAt(p.x, p.y) - length(p - torsoBVH.closest(p)));
			}
		}
		if (need <= 0) break;
		lift += need + 0.05;
	}
	for (Mesh& m : headParts)
		for (V3& p : m.v) p.z += lift;
	headBottom += lift;

	// The head on its grid: its centre of mass, and where there is room.
	std::vector<const Mesh*> headInputs;
	for (const Mesh& m : headParts) headInputs.push_back(&m);
	Voxels headGrid = voxelize(headInputs, voxel, log, 1);  // solid behind short hair, for the pivot
	V3 com;
	{
		double count = 0;
		for (int k = 0; k < headGrid.nz; k += 2)
			for (int j = 0; j < headGrid.ny; j += 2)
				for (int i = 0; i < headGrid.nx; i += 2) {
					V3 q = headGrid.lo + V3(i, j, k) * headGrid.voxel;
					if (!headGrid.solidAt(q)) continue;
					com += q;
					count++;
				}
		if (!count) throw std::runtime_error("bobblehead: the head is empty");
		com = com / count;
	}

	// The pivot: over the neck, leaning towards the centre of mass, and
	// above it, with a wall of head all round the hollow.
	double dx = com.x - cx, dy = com.y - cy, off = std::hypot(dx, dy), most = 0.4 * neckRadius;
	if (off > most) {
		dx *= most / off;
		dy *= most / off;
	}
	// But not so far that the post reaches the neck's edge that way, where
	// the shirt curves in under it and leaves a notch beside the post.
	if (off > 1e-9 && std::hypot(dx, dy) > 1e-9) {
		const double ux = dx / std::hypot(dx, dy), uy = dy / std::hypot(dx, dy);
		double edge = 0;  // how far the neck reaches that way
		for (size_t i = 0; i < body.v.size(); i++) {
			if (!neck[i]) continue;
			double vx = body.v[i].x - cx, vy = body.v[i].y - cy, r = std::hypot(vx, vy);
			if (r > 1e-9 && (vx * ux + vy * uy) > 0.9 * r) edge = std::max(edge, vx * ux + vy * uy);
		}
		const double room = std::max(0.0, edge - rp - 0.8), now = std::hypot(dx, dy);
		if (edge > 0 && now > room) dx *= room / now, dy *= room / now;
	}
	double ax = cx + dx, ay = cy + dy;
	const double Rr = rb + c, apexAbove = Rr / std::sin(alpha), wall = 1.6;
	// The post and its knob: a cone under the knob (no flatter than alpha)
	// and a dome on it, which the head rests on; and round them the hollow,
	// the knob with room round it, a cone over it, and a channel down to the
	// neck that widens, so the head can rock.
	struct Pivot {
		double pz, zk0, zk1;
	};
	auto pivotAt = [&](double pz) { Pivot v{pz, 0, pz - 0.5 * rb}; v.zk0 = v.zk1 - (rb - rp) / std::tan(alpha); return v; };
	const double zPost = neckBase - 3.0;
	// By reference, so each pivot tried takes ax and ay as they are then.
	auto knobAt = [&](const Pivot& v) {
		return [=](const V3& p) {
			double rho = std::hypot(p.x - ax, p.y - ay), z = p.z;
			double stem = std::max(rho - rp, std::max(zPost - z, z - v.pz));
			double cone = std::max((rho - rp - (z - v.zk0) * std::tan(alpha)) * std::cos(alpha), std::max(v.zk0 - z, z - v.zk1));
			double cyl = std::max(rho - rb, std::max(v.zk1 - z, z - v.pz));
			double dome = std::hypot(rho, z - v.pz) - rb;
			return std::min(std::min(stem, cone), std::min(cyl, dome));
		};
	};
	auto hollowAt = [&](const Pivot& v) {
		auto knob = knobAt(v);
		const double zApex = v.pz + apexAbove;
		return [=](const V3& p) {
			double rho = std::hypot(p.x - ax, p.y - ay);
			double round = knob(p) - c;
			double roof = std::max(rho * std::cos(alpha) - (zApex - p.z) * std::sin(alpha), v.pz + Rr * std::sin(alpha) - p.z);
			double channel =
			    std::max((rho - (rp + c + std::max(0.0, v.zk0 - p.z) * std::tan(flare))) * std::cos(flare), p.z - v.zk0);
			return std::min(round, std::min(roof, channel));
		};
	};
	auto fits = [&](const Pivot& v) {
		auto hollow = hollowAt(v);
		const double reach = Rr + wall + 0.5, step = 0.5;
		for (double z = v.zk0; z <= v.pz + apexAbove + wall; z += step)
			for (double y = ay - reach; y <= ay + reach; y += step)
				for (double x = ax - reach; x <= ax + reach; x += step) {
					V3 q(x, y, z);
					if (hollow(q) <= wall && !headGrid.solidAt(q)) return false;
				}
		return true;
	};
	// From a little above the centre of mass down to just above it; failing
	// that, higher up the head (it still hangs upright), then the same again
	// moved over towards the centre of mass.
	auto search = [&](Pivot& found) {
		for (double h = 0.12; h > 0.009; h -= 0.005)
			if (fits(found = pivotAt(com.z + h * unit))) return true;
		for (double h = 0.125; h < 0.4; h += 0.005)
			if (fits(found = pivotAt(com.z + h * unit))) return true;
		return false;
	};
	Pivot pivot;
	bool placed = search(pivot);
	for (int k = 1; !placed && k <= 4; k++) {
		ax = cx + dx + (com.x - cx - dx) * k / 4;
		ay = cy + dy + (com.y - cy - dy) * k / 4;
		placed = search(pivot);
	}
	if (!placed) throw std::runtime_error("bobblehead: no room in the head for the pivot");
	const double pz = pivot.pz, zk0 = pivot.zk0, zk1 = pivot.zk1, zApex = pz + apexAbove;
	std::snprintf(buf, sizeof buf,
	              "Bobblehead: head lifted %.2f, pivot %.2f above its centre of mass, post %.2f thick, knob %.2f, "
	              "%.2f room round them",
	              lift, pz - com.z, 2 * rp, 2 * rb, c);
	log(buf);

	// The neck goes; the post comes up out of the shoulders in its place.
	keepFaces(body, [&](int f) { return faceTag(body, f) != kTagNeck; });
	compact(body);
	fillHoles(body);

	// Below the head the post is as thick as the neck it replaces, so it looks
	// like one and doesn't snap there; it narrows at 45 degrees (no support)
	// to the thin post only just under the head, clear of it as it rocks.
	const double rs = std::max(rp, 0.85 * neckRadius - std::hypot(ax - cx, ay - cy));
	const double zNarrow = headBottom - clearOfBody;
	std::vector<std::pair<double, double>> profile{{0, zPost}, {rp, zPost}};
	if (rs > rp + 0.5 && zNarrow < zk0 && zNarrow - (rs - rp) > zPost + 1) {
		std::snprintf(buf, sizeof buf, "Bobblehead: neck %.2f thick up to %.2f under the head", 2 * rs, clearOfBody + rs - rp);
		log(buf);
		profile.push_back({rs, zPost});
		profile.push_back({rs, zNarrow - (rs - rp)});
		profile.push_back({rp, zNarrow});
	}
	profile.insert(profile.end(), {{rp, zk0}, {rb, zk1}, {rb, pz}});
	for (int k = 1; k < 16; k++) {
		double a = M_PI / 2 * k / 16;
		profile.push_back({rb * std::cos(a), pz + rb * std::sin(a)});
	}
	profile.push_back({0, pz + rb});
	Mesh post = lathe(profile, ax, ay, 64);
	Cut hollow;
	hollow.distance = hollowAt(pivot);
	const double reach = rb + c + (zk0 - (headBottom - 3)) * std::tan(flare) + 1;
	hollow.lo = V3(ax - reach, ay - reach, headBottom - 3);
	hollow.hi = V3(ax + reach, ay + reach, zApex + 1);
	tick("bobble");

	FuseExtras headExtras;
	headExtras.cuts.push_back(hollow);
	Mesh head = contour(headGrid, log, headExtras);
	headGrid = Voxels();
	finishWithCuts(head, headExtras.cuts, voxel, o.maxTriangles / 2);
	std::snprintf(buf, sizeof buf, "Head: %zu triangles", head.f.size());
	log(buf);
	tick("fuse head");

	std::vector<Mesh> bodyParts{body, post};
	if (o.base) bodyParts.push_back(makeBase({body}, unit));
	std::vector<const Mesh*> bodyInputs;
	for (const Mesh& m : bodyParts) {
		bodyInputs.push_back(&m);
	}
	// The collar cut level at the foot of the neck, all round the post (the
	// hole the neck leaves is capped unevenly, peaking at the front), and sunk
	// into a bowl wherever the head hangs lower, with room for it to rock.
	FuseExtras bodyExtras;
	Cut collar;
	const double zCollar = neckBase, cell = 0.25;
	const int nc = std::max(2, int(std::ceil(2 * reachOut / cell)) + 1);
	const double gx = cx - reachOut, gy = cy - reachOut;
	auto bowl = std::make_shared<std::vector<double>>(size_t(nc) * nc, zCollar);
	double zLow = zCollar;
	for (const Mesh& m : headParts)
		for (const V3& p : m.v) {
			if (std::fabs(p.x - cx) > reachOut + clearOfBody || std::fabs(p.y - cy) > reachOut + clearOfBody) continue;
			const double room = roomAt(p.x, p.y), zc = p.z - room;
			if (zc >= zCollar) continue;
			const int i0 = std::max(0, int((p.x - room - gx) / cell)), i1 = std::min(nc - 1, int((p.x + room - gx) / cell) + 1);
			const int j0 = std::max(0, int((p.y - room - gy) / cell)), j1 = std::min(nc - 1, int((p.y + room - gy) / cell) + 1);
			for (int j = j0; j <= j1; j++)
				for (int i = i0; i <= i1; i++)
					if (std::hypot(gx + i * cell - p.x, gy + j * cell - p.y) <= room) {
						double& b = (*bowl)[size_t(j) * nc + i];
						b = std::min(b, zc);
						zLow = std::min(zLow, zc);
					}
		}
	collar.distance = [=](const V3& p) {
		const double fx = std::clamp((p.x - gx) / cell, 0.0, nc - 1.001), fy = std::clamp((p.y - gy) / cell, 0.0, nc - 1.001);
		const int i = int(fx), j = int(fy);
		const double u = fx - i, v = fy - j;
		const double* b = bowl->data() + size_t(j) * nc + i;
		const double zCut = (b[0] * (1 - u) + b[1] * u) * (1 - v) + (b[nc] * (1 - u) + b[nc + 1] * u) * v;
		const double rho = std::hypot(p.x - cx, p.y - cy);
		return std::max(std::max(zCut - p.z, rho - reachOut), rp - std::hypot(p.x - ax, p.y - ay));
	};
	collar.lo = V3(cx - reachOut, cy - reachOut, zLow - voxel);
	// Up to the knob: a collar that rises at the front reaches into the head.
	collar.hi = V3(cx + reachOut, cy + reachOut, zk0);
	bodyExtras.cuts.push_back(collar);
	Mesh rest = fuse(bodyInputs, voxel, log, bodyExtras);
	finishWithCuts(rest, bodyExtras.cuts, voxel, o.maxTriangles / 2);
	std::snprintf(buf, sizeof buf, "Body: %zu triangles", rest.f.size());
	log(buf);
	tick("fuse body");

	Mesh all = rest;
	all.append(head);
	V3 lo, hi;
	all.bounds(lo, hi);
	for (V3& p : all.v) p.z -= lo.z;
	dropped = lo.z;
	std::snprintf(buf, sizeof buf, "Printable: head and body in place, %zu faces, %d non-manifold edges", all.f.size(),
	              countNonManifoldEdges(all));
	log(buf);
	return all;
}

/** The head's parts ready to draw flat, and what they draw in (head units). */
struct FlatParts {
	Image external;
	std::vector<FacePart> parts;
	std::vector<Mesh> patterns;  // hats before smoothing, to look their texture up on
	FaceSource source;
};

void prepareFlat(std::vector<Part>& parts, Bytes maskBytes, FlatParts& out,
                 const std::function<void(const std::string&)>& log) {
	if (maskBytes.size && !out.external.load(maskBytes.data, maskBytes.size)) log("Warning: could not read the mask PNG");
	out.patterns.reserve(parts.size());  // FacePart points into it
	for (Part& p : parts) {
		bool overlay = has(p.name, "Mask") || has(p.name, "NoseLine") || has(p.name, "Glass") || has(p.name, "Xlu");
		weld(p.mesh, 0.0001);
		FacePart f;
		if (has(p.name, "Cap") && !p.texture.empty()) {
			out.patterns.push_back(p.mesh);
			f.pattern = &out.patterns.back();
		}
		bool hair = has(p.name, "Hair") || has(p.name, "Beard");
		if (!overlay) subdivide(p.mesh, 2, 2, hair ? kHairCrease : 0);  // smooth outlines, the hair's sharp tips kept
		f.name = p.name;
		f.mesh = &p.mesh;
		f.texture = has(p.name, "Mask") && !out.external.empty() ? &out.external : &p.texture;
		out.parts.push_back(f);
	}

	// What is drawn, from a quick drawing: its box.
	double x0, z0, x1, z1;
	faceBounds(out.parts, x0, z0, x1, z1);
	if (!(x1 > x0)) throw std::runtime_error("head: nothing to draw");
	const double unit = x1 - x0;
	FaceArt rough = drawFace(out.parts, unit / 200, unit / 120, 0);
	FaceSource& source = out.source;
	source.x0 = source.z0 = 1e300;
	source.x1 = source.z1 = -1e300;
	for (int j = 0; j < rough.head.h; j++)
		for (int i = 0; i < rough.head.w; i++)
			if (rough.head.at(i, j)) {
				source.x0 = std::min(source.x0, rough.head.cx(i) - rough.head.px);
				source.x1 = std::max(source.x1, rough.head.cx(i) + rough.head.px);
				source.z0 = std::min(source.z0, rough.head.cy(j) - rough.head.px);
				source.z1 = std::max(source.z1, rough.head.cy(j) + rough.head.px);
			}
	const std::vector<FacePart>* drawn = &out.parts;
	source.draw = [drawn](double px, double line, double minWidth) { return drawFace(*drawn, px, line, minWidth); };
}

/** A coin or a stamp: the head drawn flat from the front, with lettering. */
Mesh flatMii(std::vector<Part>& parts, Bytes maskBytes, const Options& o,
             const std::function<void(const std::string&)>& log, const std::function<void(const char*)>& tick) {
	FlatParts flat;
	prepareFlat(parts, maskBytes, flat, log);
	const FaceSource& source = flat.source;
	tick("face art");

	Font font;
	bool lettered = false;
	if (!o.text.empty()) {
		if (o.font.size) lettered = font.load(o.font.data, o.font.size);
		if (!lettered) log("Warning: no font to letter the text with; leaving it off");
	}
	TrinketOptions t;
	t.make = o.make;
	t.size = o.size;
	t.square = o.squareCoin;
	t.faceShape = o.faceCoin;
	t.keychain = o.keychain;
	t.rim = o.rim;
	t.engraved = o.engraved;
	t.text = o.text;
	t.textBelow = o.textBelow;
	t.border = o.border;
	t.inkRoom = o.inkRoom;
	t.fit = o.fit;
	t.assembled = o.assembled;
	t.maxTriangles = o.maxTriangles;
	Mesh m = makeTrinket(source, lettered ? &font : nullptr, t, log, tick);
	char buf[160];
	std::snprintf(buf, sizeof buf, "Printable: %zu faces, %d non-manifold edges", m.f.size(), countNonManifoldEdges(m));
	log(buf);
	return m;
}

/** An articulated Mii: the figure drawn flat, its arms and legs on joints
 *  that print in place (flexi.cpp). */
Mesh articulatedMii(std::vector<Part>& parts, Bytes maskBytes, Bytes bodyBytes, const Options& o,
                    const std::function<void(const std::string&)>& log, const std::function<void(const char*)>& tick) {
	if (o.body != 'm' && o.body != 'f') throw std::runtime_error("articulated: it needs a body");
	if (!bodyBytes.size) throw std::runtime_error("body: no body model given");
	FlatParts flat;
	prepareFlat(parts, maskBytes, flat, log);
	tick("face art");

	Body body(bodyBytes.data, bodyBytes.size, o.height, o.build);
	FlexiInput in;
	in.face = flat.source;
	auto pose = [&]() {
		in.body = body.inHeadFrame();
		for (Mesh& m : in.body)
			for (V3& p : m.v) p = toZUp(p);
		in.tags = body.faceTags();
		auto joint = [&](const char* name) { return toZUp(body.jointInHeadFrame(name)); };
		in.shoulderL = joint("arm_l1");
		in.shoulderR = joint("arm_r1");
		in.hipL = joint("foot_l1");
		in.hipR = joint("foot_r1");
	};
	pose();
	// Arms and legs at least 3 mm wide flat, whatever the Mii's build.
	const double tall = std::clamp(o.size > 0 ? o.size : 100.0, 70.0, 200.0);
	const double mmPerUnit = tall / flexiHeight(in);
	int moved = body.thickenLimbs(1.5 / mmPerUnit / kHeadToBody);
	pose();
	char buf[200];
	std::snprintf(buf, sizeof buf, "Body: height=%d build=%d, %d limb vertices held at the printable minimum", o.height,
	              o.build, moved);
	log(buf);
	tick("body");

	FlexiOptions fo;
	fo.size = o.size;
	fo.fit = o.fit;
	fo.maxTriangles = o.maxTriangles;
	Mesh m = makeFlexi(in, fo, log, tick);
	std::snprintf(buf, sizeof buf, "Printable: %zu faces, %d non-manifold edges", m.f.size(), countNonManifoldEdges(m));
	log(buf);
	return m;
}

// Multi-material: each face of the print is painted the filament slot of the
// nearest part it was made from. Slots count from 1, as slicers number them.
enum Slot : int { kSkin = 1, kHair, kBlack, kShirt, kWhite, kBrow, kBase };

struct PaintSource {
	const Mesh* mesh;
	std::function<int(int)> slot;  // of a face of mesh
};

/** The face's features flat on it, painted: whatever lies within reach of
 *  it takes its slot instead (eye whites, which are not raised). */
struct PaintSheet {
	Mesh mesh;
	std::vector<int> slots;
	double reach = 0;
};

std::vector<int> paintFaces(const Mesh& out, const std::vector<PaintSource>& sources, const PaintSheet* sheet = nullptr) {
	// Every source in one tree, so each face takes a single lookup.
	Mesh all;
	std::vector<int> slotOf;
	for (const PaintSource& s : sources) {
		all.append(*s.mesh);
		for (size_t f = 0; f < s.mesh->f.size(); f++) slotOf.push_back(s.slot(int(f)));
	}
	all.uv.clear();
	BVH tree(all);
	std::unique_ptr<BVH> sheetTree;
	V3 lo, hi;
	if (sheet && !sheet->mesh.f.empty()) {
		sheetTree = std::make_unique<BVH>(sheet->mesh);
		sheet->mesh.bounds(lo, hi);
		lo = lo - V3(sheet->reach, sheet->reach, sheet->reach);
		hi = hi + V3(sheet->reach, sheet->reach, sheet->reach);
	}
	std::vector<int> slots(out.f.size(), kSkin);
	for (size_t f = 0; f < out.f.size(); f++) {
		const Tri& t = out.f[f];
		const V3 c = (out.v[t[0]] + out.v[t[1]] + out.v[t[2]]) * (1.0 / 3);
		int face = -1;
		if (sheetTree && c.x >= lo.x && c.y >= lo.y && c.z >= lo.z && c.x <= hi.x && c.y <= hi.y && c.z <= hi.z) {
			V3 q = sheetTree->closest(c, &face);
			if (face >= 0 && length(q - c) <= sheet->reach) {
				slots[f] = sheet->slots[face];
				continue;
			}
		}
		face = -1;
		tree.closest(c, &face);
		if (face >= 0) slots[f] = slotOf[face];
	}
	return slots;
}

/** One file stored deflated in a zip being written to out; adds its central record to dir. */
void zipAdd(std::vector<uint8_t>& out, std::vector<uint8_t>& dir, uint16_t& count, const std::string& name,
            const std::string& data) {
	z_stream z{};
	if (deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) throw std::runtime_error("3mf: zlib");
	std::vector<uint8_t> packed(deflateBound(&z, uLong(data.size())));
	z.next_in = (Bytef*)data.data();
	z.avail_in = uInt(data.size());
	z.next_out = packed.data();
	z.avail_out = uInt(packed.size());
	int r = deflate(&z, Z_FINISH);
	deflateEnd(&z);
	if (r != Z_STREAM_END) throw std::runtime_error("3mf: deflate failed");
	packed.resize(z.total_out);
	const uint32_t crc = uint32_t(crc32(0, (const Bytef*)data.data(), uInt(data.size())));
	const uint32_t offset = uint32_t(out.size());
	auto put = [](std::vector<uint8_t>& b, uint32_t v, int n) {
		for (int i = 0; i < n; i++) b.push_back(uint8_t(v >> (8 * i)));
	};
	auto common = [&](std::vector<uint8_t>& b) {  // version needed .. name length
		put(b, 20, 2), put(b, 0, 2), put(b, 8, 2), put(b, 0, 2), put(b, 0x21, 2);  // deflate, 1980-01-01
		put(b, crc, 4), put(b, uint32_t(packed.size()), 4), put(b, uint32_t(data.size()), 4), put(b, uint32_t(name.size()), 2);
	};
	put(out, 0x04034b50, 4), common(out), put(out, 0, 2);
	out.insert(out.end(), name.begin(), name.end());
	out.insert(out.end(), packed.begin(), packed.end());
	put(dir, 0x02014b50, 4), put(dir, 20, 2), common(dir);
	put(dir, 0, 2), put(dir, 0, 2), put(dir, 0, 2), put(dir, 0, 2), put(dir, 0, 4), put(dir, offset, 4);
	dir.insert(dir.end(), name.begin(), name.end());
	count++;
}

/** A 3MF of m, each face painted its slot the way PrusaSlicer
 *  (slic3rpe:mmu_segmentation) and Bambu Studio and OrcaSlicer (paint_color) read it. */
std::vector<uint8_t> export3MF(const Mesh& m, std::vector<int> slots, int filaments) {
	// Fewer filaments: the base goes with the skin and the eyebrows with the hair, then the white with the skin.
	for (int& s : slots) {
		if (filaments < 7 && s == kBase) s = kSkin;
		if (filaments < 7 && s == kBrow) s = kHair;
		if (filaments < 5 && s == kWhite) s = kSkin;
	}
	// A whole (unsplit) triangle: slots 1 and 2 are one hex digit, 3 to 16 two.
	auto paint = [](int s) -> std::string {
		if (s == 1) return "4";
		if (s == 2) return "8";
		const char* hex = "0123456789ABCDEF";
		return std::string{hex[std::clamp(s - 3, 0, 13)], 'C'};
	};
	std::string x;
	x.reserve(m.v.size() * 48 + m.f.size() * 90 + 1024);
	x += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<model unit=\"millimeter\" xml:lang=\"en-US\" "
	     "xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\" "
	     "xmlns:slic3rpe=\"http://schemas.slic3r.org/3mf/2017/06\">\n"
	     "<metadata name=\"Application\">PrintMiiOut</metadata>\n<resources>\n"
	     "<object id=\"1\" name=\"Mii\" type=\"model\"><mesh><vertices>\n";
	char buf[160];
	for (const V3& p : m.v) {
		std::snprintf(buf, sizeof buf, "<vertex x=\"%.4f\" y=\"%.4f\" z=\"%.4f\"/>\n", p.x, p.y, p.z);
		x += buf;
	}
	x += "</vertices><triangles>\n";
	for (size_t f = 0; f < m.f.size(); f++) {
		std::string c = paint(slots[f]);
		std::snprintf(buf, sizeof buf, "<triangle v1=\"%d\" v2=\"%d\" v3=\"%d\" paint_color=\"%s\" slic3rpe:mmu_segmentation=\"%s\"/>\n",
		              m.f[f][0], m.f[f][1], m.f[f][2], c.c_str(), c.c_str());
		x += buf;
	}
	x += "</triangles></mesh></object>\n</resources>\n<build><item objectid=\"1\"/></build>\n</model>\n";

	std::vector<uint8_t> out, dir;
	uint16_t count = 0;
	zipAdd(out, dir, count, "[Content_Types].xml",
	       "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
	       "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
	       "<Default Extension=\"model\" ContentType=\"application/vnd.ms-package.3dmanufacturing-3dmodel+xml\"/></Types>\n");
	zipAdd(out, dir, count, "_rels/.rels",
	       "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
	       "<Relationship Target=\"/3D/3dmodel.model\" Id=\"rel0\" "
	       "Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel\"/></Relationships>\n");
	zipAdd(out, dir, count, "3D/3dmodel.model", x);
	const uint32_t dirAt = uint32_t(out.size()), dirSize = uint32_t(dir.size());
	out.insert(out.end(), dir.begin(), dir.end());
	auto put = [&](uint32_t v, int n) {
		for (int i = 0; i < n; i++) out.push_back(uint8_t(v >> (8 * i)));
	};
	put(0x06054b50, 4), put(0, 2), put(0, 2), put(count, 2), put(count, 2), put(dirSize, 4), put(dirAt, 4), put(0, 2);
	return out;
}

/** A binary STL, written straight out: assimp's exporter copies the mesh
 *  twice over, which is more memory than some browsers will give. */
std::vector<uint8_t> exportSTL(const Mesh& m) {
	if (m.f.empty()) throw std::runtime_error("nothing left to print: the model came out empty");
	std::vector<uint8_t> out(84 + 50 * m.f.size(), 0);
	uint32_t n = uint32_t(m.f.size());
	std::memcpy(&out[80], &n, 4);
	uint8_t* w = &out[84];
	for (const Tri& t : m.f) {
		const V3 &a = m.v[t[0]], &b = m.v[t[1]], &c = m.v[t[2]];
		V3 nn = cross(b - a, c - a);
		double len = length(nn);
		if (len > 0) nn = nn * (1.0 / len);
		float f[12] = {float(nn.x), float(nn.y), float(nn.z), float(a.x), float(a.y), float(a.z),
		               float(b.x),  float(b.y),  float(b.z),  float(c.x), float(c.y), float(c.z)};
		std::memcpy(w, f, 48);  // little endian, as STL is, on every target
		w += 50;
	}
	return out;
}

}  // namespace

FlatFace drawFlatFace(Bytes headBytes, Bytes maskBytes, int across) {
	std::vector<Part> parts = loadHead(headBytes);
	FlatParts flat;
	prepareFlat(parts, maskBytes, flat, [](const std::string&) {});
	const FaceSource& src = flat.source;
	across = std::max(64, std::min(across, 4096));
	// Drawn at twice the size and averaged down, for smooth edges. Lines as
	// bold as the stamps' and nothing finer than a printer keeps.
	if (!(src.x1 > src.x0 && src.z1 > src.z0)) throw std::runtime_error("flat face: empty head mask");
	const double width = src.x1 - src.x0, px = width / (2 * across);
	FaceArt art = src.draw(px, width / 48, width / 90);
	const double pad = width * 0.01;
	const int i0 = std::max(0, int(std::floor((src.x0 - pad - art.ink.x0) / px)));
	const int i1 = std::min(art.ink.w, int(std::ceil((src.x1 + pad - art.ink.x0) / px)));
	const int j0 = std::max(0, int(std::floor((src.z0 - pad - art.ink.y0) / px)));
	const int j1 = std::min(art.ink.h, int(std::ceil((src.z1 + pad - art.ink.y0) / px)));
	FlatFace out;
	out.width = (i1 - i0) / 2;
	out.height = (j1 - j0) / 2;
	out.ink.assign(size_t(out.width) * out.height, 0);
	out.head.assign(out.ink.size(), 0);
	for (int y = 0; y < out.height; y++)
		for (int x = 0; x < out.width; x++) {
			int ink = 0, head = 0;
			for (int dy = 0; dy < 2; dy++)
				for (int dx = 0; dx < 2; dx++) {
					// Rows go top down; the grid's go up.
					int i = i0 + 2 * x + dx, j = j1 - 1 - (2 * y + dy);
					ink += art.ink.at(i, j) ? 1 : 0;
					head += art.head.at(i, j) ? 1 : 0;
				}
			out.ink[size_t(y) * out.width + x] = uint8_t(ink * 255 / 4);
			out.head[size_t(y) * out.width + x] = uint8_t(head * 255 / 4);
		}
	return out;
}

std::vector<uint8_t> generate(Bytes headBytes, Bytes maskBytes, Bytes bodyBytes, const Options& o) {
	using clock = std::chrono::steady_clock;
	const auto t0 = clock::now();
	auto last = t0;
	auto log = [&](const std::string& s) {
		if (o.log) o.log(s);
	};
	auto tick = [&](const char* stage) {
		auto now = clock::now();
		char buf[128];
		std::snprintf(buf, sizeof buf, "[%6.2fs] %s: %.2fs", std::chrono::duration<double>(now - t0).count(), stage,
		              std::chrono::duration<double>(now - last).count());
		last = now;
		log(buf);
	};
	char buf[256];

	std::vector<Part> parts = loadHead(headBytes);
	if (o.make == Make::Coin || o.make == Make::Keychain || o.make == Make::Stamp || o.make == Make::SquareStamp) {
		Mesh m = flatMii(parts, maskBytes, o, log, tick);
		std::vector<uint8_t> stl = exportSTL(m);
		tick("export");
		return stl;
	}
	if (o.make == Make::Articulated) {
		Mesh m = articulatedMii(parts, maskBytes, bodyBytes, o, log, tick);
		std::vector<uint8_t> stl = exportSTL(m);
		tick("export");
		return stl;
	}
	if (o.make == Make::Bobblehead && o.body != 'm' && o.body != 'f')
		throw std::runtime_error("bobblehead: it needs a body");
	std::vector<Part*> glass, masks, opaque;
	for (Part& p : parts) {
		if (has(p.name, "NoseLine")) continue;  // a 2D shadow quad
		if (has(p.name, "Glass"))
			glass.push_back(&p);
		else if (has(p.name, "Mask") || has(p.name, "Xlu"))
			masks.push_back(&p);
		else
			opaque.push_back(&p);
	}
	if (opaque.empty()) throw std::runtime_error("head: no opaque shapes in the GLB");

	// Weld UV-seam split vertices, but leave the open seams the shells share.
	for (Part* p : opaque) weld(p->mesh, 0.0001);
	for (Part* p : masks) weld(p->mesh, 0.0001);
	for (Part* p : opaque) {
		bool hair = has(p->name, "Hair") || has(p->name, "Beard");
		subdivide(p->mesh, 3, hair ? std::clamp(o.hairSmoothing, 0, 3) : 3, hair ? kHairCrease : 0);
	}
	for (Part* p : opaque) {
		if (has(p->name, "Cap")) embossCap(p->mesh, p->texture);
		if (has(p->name, "Hair")) thickenHair(p->mesh);
	}
	tick("import and smooth shells");

	// The mask_only PNG replaces the mask texture embedded in the GLB.
	Image external;
	if (maskBytes.size && !external.load(maskBytes.data, maskBytes.size)) log("Warning: could not read the mask PNG");
	const Mesh* faceline = nullptr;
	for (Part* p : opaque)
		if (has(p->name, "Faceline")) faceline = &p->mesh;
	// The chin: where a head printed alone is cut flat to stand.
	double chinZ = 1e300;
	if (faceline)
		for (const V3& v : faceline->v) chinZ = std::min(chinZ, v.z);
	std::unique_ptr<BVH> facelineBVH;
	if (faceline) facelineBVH = std::make_unique<BVH>(*faceline);
	std::vector<Mesh> pieces;
	pieces.emplace_back();  // the head goes first
	PaintSheet sheet;  // multi-material: the features flat on the face
	for (Part* p : masks) {
		const Image& img = has(p->name, "Mask") && !external.empty() ? external : p->texture;
		Mesh paint;
		std::vector<int> inks;
		Mesh feature = embossMask(p->mesh, img, faceline, facelineBVH.get(), o.mmu ? &paint : nullptr, &inks);
		if (!feature.f.empty()) pieces.push_back(std::move(feature));
		sheet.mesh.append(paint);
		for (int k : inks) sheet.slots.push_back(k == kInkWhite ? kWhite : k == kInkBrow ? kBrow : kBlack);
	}
	facelineBVH.reset();
	// Each raised feature face: the slot of the flat feature it stands on.
	std::vector<std::vector<int>> featureSlots;
	if (o.mmu && !sheet.mesh.f.empty()) {
		BVH tree(sheet.mesh);
		for (size_t i = 1; i < pieces.size(); i++) {
			const Mesh& m = pieces[i];
			std::vector<int> slots(m.f.size(), kBlack);
			for (size_t f = 0; f < m.f.size(); f++) {
				int face = -1;
				tree.closest((m.v[m.f[f][0]] + m.v[m.f[f][1]] + m.v[m.f[f][2]]) * (1.0 / 3), &face);
				if (face >= 0 && sheet.slots[face] == kBrow) slots[f] = kBrow;
			}
			featureSlots.push_back(std::move(slots));
		}
	}
	tick("emboss face features");

	std::vector<Mesh> shells;
	std::vector<int> shellSlot, headShell;  // the slot of each shell, the shell of each head face
	for (Part* p : opaque) {
		shells.push_back(std::move(p->mesh));
		shellSlot.push_back(has(p->name, "Hair") || has(p->name, "Beard") ? kHair : has(p->name, "Cap") ? kShirt : kSkin);
	}
	Mesh head = mergeHead(shells, o.body != 0, o.mmu ? &headShell : nullptr);
	shells.clear();
	V3 lo, hi;
	head.bounds(lo, hi);
	const double unit = hi.x - lo.x;
	std::snprintf(buf, sizeof buf, "Head: %d open edges, %zu faces, %.2f wide", countOpenEdges(head), head.f.size(), unit);
	log(buf);
	tick("merge head");

	if (!glass.empty()) {
		BVH headBVH(head);
		for (Part* p : glass) {
			Mesh g = buildGlasses(p->mesh, p->texture, head, headBVH, unit, kVoxelSize);
			if (!g.f.empty()) pieces.push_back(std::move(g));
		}
		tick("glasses");
	}
	pieces[0] = std::move(head);
	const size_t headPieces = pieces.size();  // the head, then its face features and glasses
	auto headPaint = [&]() {
		std::vector<PaintSource> src;
		src.push_back({&pieces[0], [&](int f) { int s = headShell[f]; return s >= 0 ? shellSlot[s] : int(kSkin); }});
		for (size_t i = 1; i < headPieces; i++) {
			const std::vector<int>* fs = i - 1 < featureSlots.size() ? &featureSlots[i - 1] : nullptr;  // else glasses
			src.push_back({&pieces[i], [fs](int f) { return fs ? (*fs)[f] : int(kBlack); }});
		}
		return src;
	};
	// Faces filled in after tagging carry 0: the shirt.
	auto bodySlot = [](const Mesh& m, int f) {
		int s = m.hasUV() ? int(std::lround(m.uv[f][0].v)) : 0;
		return s > 0 ? s : int(kShirt);
	};

	bool hasBody = false;
	Mesh b;
	std::function<int(int)> bodyPaint;
	if (o.body == 'm' || o.body == 'f') {
		if (!bodyBytes.size) throw std::runtime_error("body: no body model given");
		Body body(bodyBytes.data, bodyBytes.size, o.height, o.build);
		int moved = body.thickenLimbs(unit * kMinLimbRadius / kHeadToBody);
		V3 s = body.scale();
		std::snprintf(buf, sizeof buf,
		              "Body: height=%d build=%d scale=[%.3f, %.3f, %.3f], %d limb vertices held at the printable "
		              "minimum, head tilted %.1f deg",
		              o.height, o.build, s.x, s.y, s.z, moved, body.headTiltDegrees());
		log(buf);

		// Turn the head as the pose turns the head bone, in Z up: C R C^T.
		Mat4 r = body.headRotation();
		auto rotate = [&](const V3& p) {
			V3 y(p.x, p.z, -p.y);  // Z up to Y up
			return toZUp(r.point(y));
		};
		for (Mesh& m : pieces)
			for (V3& p : m.v) p = rotate(p);
		for (V3& p : sheet.mesh.v) p = rotate(p);

		std::vector<Mesh> bodyParts = body.inHeadFrame();
		std::vector<std::vector<int>> tags = body.faceTags();
		std::vector<std::vector<char>> hands = body.handFaces();
		for (size_t i = 0; i < bodyParts.size(); i++) {
			for (V3& p : bodyParts[i].v) p = toZUp(p);
			setFaceTags(bodyParts[i], tags[i]);  // which piece each face goes to, if split
			for (size_t f = 0; f < tags[i].size() && f < bodyParts[i].uv.size(); f++) {
				// Its filament slot rides in v (u is the split tag).
				int slot = tags[i][f] == kTagLegs ? kBlack : tags[i][f] == kTagNeck || hands[i][f] ? kSkin : kShirt;
				for (V2& c : bodyParts[i].uv[f]) c.v = float(slot);
			}
			b.append(bodyParts[i]);
		}
		// The torso and legs share a ring of vertices at the waist (or the
		// skirt hem) and the neck is open inside the head. Weld only open
		// edges, so thin limbs never collapse, then fill what stays open.
		weld(b, unit * 1e-5);
		std::vector<char> rim = openVertices(b);
		weld(b, unit * kBodySeamWeld, &rim);
		fillHoles(b);
		subdivide(b, 3);
		fillHoles(b);
		// Thin ankles, wrists and the skirt hem snap once the figure is scaled down.
		displace(b, [&](int) { return unit * kBodyThicken; });
		hasBody = true;
		tick("body");
		if (o.make == Make::Bobblehead) {
			double dropped = 0;
			const double z0 = pieces[0].v.empty() ? 0.0 : pieces[0].v[0].z;
			Mesh all = bobblehead(pieces, b, unit, o, log, tick, dropped);
			if (!pieces[0].v.empty())
				for (V3& p : sheet.mesh.v) p.z += pieces[0].v[0].z - z0;  // raised with the head
			std::vector<uint8_t> stl = exportSTL(all);
			tick("export");
			if (o.mmu) {
				// bobblehead() left the head raised where it prints and the body without its neck.
				std::vector<PaintSource> src = headPaint();
				src.push_back({&b, [&](int f) { return bodySlot(b, f); }});
				Mesh base;
				if (o.base) {
					base = makeBase({b}, unit);
					src.push_back({&base, [](int) { return int(kBase); }});
				}
				Mesh placed = all;  // where it was made, before it was set down on the bed
				for (V3& p : placed.v) p.z += dropped;
				const double vph = (std::isfinite(o.voxelsPerHead) && o.voxelsPerHead > 0) ? o.voxelsPerHead : 240.0;
				sheet.reach = 1.5 * unit / vph;
				*o.mmu = export3MF(all, paintFaces(placed, src, &sheet), o.mmuSlots);
				tick("paint");
			}
			return stl;
		}
		if (o.split) {
			Mesh all = splitFigure(pieces, b, body, unit, o, log, tick);
			std::vector<uint8_t> stl = exportSTL(all);
			tick("export");
			return stl;
		}
		std::vector<int> bodySlots(b.f.size());
		for (size_t f = 0; f < b.f.size(); f++) bodySlots[f] = bodySlot(b, int(f));
		b.uv.clear();
		pieces.push_back(std::move(b));
		bodyPaint = [&, bodySlots](int f) { return bodySlots[f]; };
	}

	if (hasBody && o.base) pieces.push_back(makeBase(pieces, unit));
	if (!hasBody && o.keychain) {
		pieces.push_back(keychainLoop(pieces[0], unit));
		log("Keychain loop on top of the head");
	}

	// The head alone stands on a flat cut under the chin instead of a base.
	FuseExtras extras;
	if (!hasBody && o.base) {
		V3 lo(1e300, 1e300, 1e300), hi(-1e300, -1e300, -1e300);
		for (const Mesh& m : pieces) {
			V3 a, b;
			m.bounds(a, b);
			lo = vmin(lo, a);
			hi = vmax(hi, b);
		}
		// Level with the chin, so it stands upright like a bust; hair
		// hanging lower behind is cut off with it.
		const double zCut = (chinZ < 1e299 ? std::max(chinZ, lo.z) : lo.z) + kHeadFlat * unit;
		Cut flat;
		flat.distance = [zCut](const V3& p) { return p.z - zCut; };
		flat.lo = V3(lo.x - unit, lo.y - unit, lo.z - unit);
		flat.hi = V3(hi.x + unit, hi.y + unit, zCut + 0.05 * unit);
		extras.cuts.push_back(flat);
		const double height = hi.z - lo.z;
		if (height > 0) {
			std::snprintf(buf, sizeof buf, "Flat bottom: cut %.1f%% of the head's height up", 100 * (zCut - lo.z) / height);
			log(buf);
		}
	}

	std::vector<const Mesh*> refs;
	for (const Mesh& m : pieces) refs.push_back(&m);
	const double vph = (std::isfinite(o.voxelsPerHead) && o.voxelsPerHead > 0) ? o.voxelsPerHead : 240.0;
	const double voxel = unit / vph;
	// The head comes first, and is solid behind its hair.
	Mesh solid = fuse(refs, voxel, log, extras, 1);
	if (!o.mmu) pieces.clear();  // painting needs them; otherwise free them for what follows
	std::snprintf(buf, sizeof buf, "Fused: %zu triangles", solid.f.size());
	log(buf);
	tick("fuse");

	if (!extras.cuts.empty()) {
		// Sanded and slimmed like the rest, the flat cut kept flat.
		finishWithCuts(solid, extras.cuts, voxel, o.maxTriangles);
		tick("sand");
		tick("specks");
	} else {
		// Voxels leave a stair-step on feature edges; two passes sand it off.
		smooth(solid, 0.5, 2);
		tick("sand");
		int dropped = dropSpecks(solid, kMinIsland);
		std::snprintf(buf, sizeof buf, "Dropped %d specks", dropped);
		log(buf);
		tick("specks");
		simplify(solid, o.maxTriangles, voxel * 0.25);
	}
	std::snprintf(buf, sizeof buf, "Printable: %zu faces, %d non-manifold edges", solid.f.size(),
	              countNonManifoldEdges(solid));
	log(buf);
	tick("tidy");

	if (o.mmu) {
		// After the head (and its features), the body, then the base or keychain loop.
		std::vector<PaintSource> src = headPaint();
		size_t next = headPieces;
		if (hasBody) src.push_back({&pieces[next++], bodyPaint});
		for (; next < pieces.size(); next++) src.push_back({&pieces[next], [](int) { return int(kBase); }});
		sheet.reach = 1.5 * voxel;
		*o.mmu = export3MF(solid, paintFaces(solid, src, &sheet), o.mmuSlots);
		pieces.clear();
		tick("paint");
	}
	std::vector<uint8_t> stl = exportSTL(solid);
	tick("export");
	return stl;
}

}  // namespace pmo
