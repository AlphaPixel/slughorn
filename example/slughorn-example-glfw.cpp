// Minimal single-file GLFW + GLAD demo for the slughorn Atlas pipeline.
//
// Loads a TTF/OTF font passed as argv[1], packs the glyphs for the word
// "slughorn" into an Atlas, uploads the two Slug textures, assembles a VAO
// from Layer data, and renders with a stripped-down Slug fragment shader.
//
// Usage: slughorn-example-glfw <font.ttf> [--curve-precision 16|32] [--strokes]
//
// --strokes adds two centerline-stroke shapes (centerline curves + strokeRadius) below the text: an
// S-curve and a zigzag. They render through slug_RenderStroke() instead of slug_Render().
//
// Interaction:
// - Left drag: orbit camera
// - Right drag: pan
// - Mouse wheel: zoom
// - P: toggle perspective / orthographic projection
// - A: toggle the AA ramp: edge (default) / axis (Lengyel's original)
// - R: reset view
// - Esc: quit
//
// No OSG, no GLM, no external math. View/projection math is computed inline.
//
// Build requirements:
//
// - slughorn (slughorn.hpp / slughorn.cpp) with SLUGHORN_FREETYPE=ON
// - FreeType 2
// - GLFW 3.x
// - GLAD (GL 3.3 core, generated for your platform)
//
// See example/CMakeLists.txt for the build target.
//
// Shader uniforms (intentionally renamed away from osgSlug names):
//
// u_mvp          mat4       view-projection transform
// u_time         float      seconds since start
// u_aaAxis       bool       true = axis ramp, false = edge ramp
// u_curveTexture sampler2D  (unit 0) RGBA32F curve data
// u_bandTexture  usampler2D (unit 1) RG16UI band data

#include "slughorn/freetype.hpp"

#include <glad/glad.h>
#include <GLFW/glfw3.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <iterator>
#include <vector>
#include <string>

#include <unistd.h>

using namespace slughorn::literals;
using slughorn::slug_t;

// ============================================================================
// Inline shaders
// ============================================================================

static const char* k_VertSrc = R"(
#version 330 core

layout(location = 0) in vec3 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec4 a_emCoord;
layout(location = 3) in vec4 a_bandTransform; // bandScaleX/Y, bandOffsetX/Y
layout(location = 4) in vec4 a_shapeData; // bandTexX/Y, bandMaxX/Y
layout(location = 5) in float a_effectId; // unused in this demo, carried through
layout(location = 6) in float a_strokeRadius; // > 0: a centerline-stroke shape

uniform mat4 u_mvp;
uniform float u_time;

out vec2 v_emCoord;
out vec2 v_uv;
out vec4 v_color;

flat out vec4 v_bandTransform;
flat out vec4 v_shapeData;
flat out float v_strokeRadius;

void main() {
	v_emCoord = a_emCoord.xy;
	v_uv = a_emCoord.zw;
	v_color = a_color;
	v_bandTransform = a_bandTransform;
	v_shapeData = a_shapeData;
	v_strokeRadius = a_strokeRadius;

	gl_Position = u_mvp * vec4(a_position, 1.0);
}
)";

// Fragment shader: Slug core only. No debug modes, no effect branches -- just
// the coverage solve and a single standard fill. Add effects / debug modes
// from osgSlug's fragment shader when needed.
static const char* k_FragSrc = R"(
#version 330 core

in vec2 v_emCoord;
in vec2 v_uv;
in vec4 v_color;

flat in vec4 v_bandTransform; // bandScaleX/Y, bandOffsetX/Y
flat in vec4 v_shapeData; // bandTexX/Y, bandMaxX/Y
flat in float v_strokeRadius;

uniform sampler2D u_curveTexture;
uniform usampler2D u_bandTexture;
uniform bool u_aaAxis;

out vec4 fragColor;

// Hardcoded to log2(512) = 9, matching the default Atlas() constructor.
// If using Atlas(uint32_t texWidth), replace with: int(log2(atlas.getTextureWidth()))
// and pass as a uniform rather than a define.
#define TEX_WIDTH 9

// Must match slughorn::Atlas::INDIRECTION_SIZE
#define SLUG_INDIRECTION_SIZE 32

// ---------------------------------------------------------------------------
// Slug core (Lengyel 2017); identical to osgSlug's implementation.
// ---------------------------------------------------------------------------

// The inputs every slug_Render*() call shares, split by lifetime: slug_Shape is where a shape
// lives in the atlas (constant across a layer's quad), slug_Fragment is one sample of it.
struct slug_Shape {
	vec4 bandTransform; // em -> band coordinate: xy = scale, zw = offset
	ivec2 glyphLoc; // band-texture texel of the shape's header
	ivec2 bandMax; // highest band index per axis
};

// emJacobian: the em-space change for a one pixel step along screen x (column 0) and screen y
// (column 1), mat2(dFdx(em), dFdy(em)).
struct slug_Fragment {
	vec2 renderCoord; // em-space sample point
	mat2 emJacobian;
};

uint slug_CalcRootCode(float y1, float y2, float y3) {
	uint i1 = floatBitsToUint(y1) >> 31u;
	uint i2 = floatBitsToUint(y2) >> 30u;
	uint i3 = floatBitsToUint(y3) >> 29u;

	uint shift = (i2 & 2u) | (i1 & ~2u);
	shift = (i3 & 4u) | (shift & ~4u);

	return ((0x2E74u >> shift) & 0x0101u);
}

// Cancellation-free roots of a*t^2 - 2*b*t + c - see slughorn::render::Sampler::_solveRoots().
vec2 slug_SolveRoots(float a, float b, float c) {
	float disc = b * b - a * c;
	float d = sqrt(max(disc, 0.0));
	float q = b >= 0.0 ? b + d : b - d;
	float tFar = q / a;
	float tNear = disc > 0.0 ? c / q : tFar;
	return b >= 0.0 ? vec2(tNear, tFar) : vec2(tFar, tNear);
}

// tangents: the curve's direction at each root, a * t - b (xy for the first root, zw for the
// second), unnormalized; only the edge ramp reads them.
vec2 slug_SolveHorizPoly(vec4 p12, vec2 p3, out vec4 tangents) {
	vec2 a = p12.xy - p12.zw * 2.0 + p3;
	vec2 b = p12.xy - p12.zw;
	float rb = 0.5 / b.y;
	vec2 t = slug_SolveRoots(a.y, b.y, p12.y);
	float t1 = t.x;
	float t2 = t.y;
	if(abs(a.y) < 1.0 / 65536.0) { t1 = p12.y * rb; t2 = t1; }
	tangents = vec4(a * t1 - b, a * t2 - b);
	return vec2(
		(a.x * t1 - b.x * 2.0) * t1 + p12.x,
		(a.x * t2 - b.x * 2.0) * t2 + p12.x
	);
}

vec2 slug_SolveVertPoly(vec4 p12, vec2 p3, out vec4 tangents) {
	vec2 a = p12.xy - p12.zw * 2.0 + p3;
	vec2 b = p12.xy - p12.zw;
	float rb = 0.5 / b.x;
	vec2 t = slug_SolveRoots(a.x, b.x, p12.x);
	float t1 = t.x;
	float t2 = t.y;
	if(abs(a.x) < 1.0 / 65536.0) { t1 = p12.x * rb; t2 = t1; }
	tangents = vec4(a * t1 - b, a * t2 - b);
	return vec2(
		(a.y * t1 - b.y * 2.0) * t1 + p12.y,
		(a.y * t2 - b.y * 2.0) * t2 + p12.y
	);
}

ivec2 slug_CalcBandLoc(ivec2 glyphLoc, uint offset) {
	ivec2 bandLoc = ivec2(glyphLoc.x + int(offset), glyphLoc.y);
	bandLoc.y += bandLoc.x >> TEX_WIDTH;
	bandLoc.x &= (1 << TEX_WIDTH) - 1;
	return bandLoc;
}

// Re-derive a curve's second texel location the same way slug_CalcBandLoc()
// re-derives a band fetch's row, instead of flat-adding to curveLoc.x. Packing today always
// aligns a curve's 2 texels to start at an even X so they never straddle a row, making this a
// no-op -- but endpoint-shared curve packing (planned) removes that alignment, so a curve's
// second texel CAN legitimately land at the start of the next row.
ivec2 slug_CalcCurveLoc(ivec2 curveLoc, int offset) {
	ivec2 loc = ivec2(curveLoc.x + offset, curveLoc.y);
	loc.y += loc.x >> TEX_WIDTH;
	loc.x &= (1 << TEX_WIDTH) - 1;
	return loc;
}

int slug_BandY(slug_Shape shape, vec2 renderCoord) {
	int q = clamp(
		int(renderCoord.y * shape.bandTransform.y + shape.bandTransform.w),
		0,
		SLUG_INDIRECTION_SIZE - 1
	);
	return int(texelFetch(u_bandTexture, ivec2(shape.glyphLoc.x + q, shape.glyphLoc.y), 0).r);
}

int slug_BandX(slug_Shape shape, vec2 renderCoord) {
	int q = clamp(
		int(renderCoord.x * shape.bandTransform.x + shape.bandTransform.z),
		0,
		SLUG_INDIRECTION_SIZE - 1
	);
	return int(texelFetch(
		u_bandTexture,
		ivec2(shape.glyphLoc.x + SLUG_INDIRECTION_SIZE + q, shape.glyphLoc.y),
		0
	).r);
}

float slug_CalcCoverage(float xcov, float ycov, float xwgt, float ywgt) {
	float coverage = max(
		abs(xcov * xwgt + ycov * ywgt) / max(xwgt + ywgt, 1.0 / 65536.0),
		min(abs(xcov), abs(ycov))
	);
	return clamp(coverage, 0.0, 1.0);
}

// Edge ramp (u_aaAxis false; slughorn::render::AARamp::Edge): each crossing's distance is
// converted to its distance across the edge in screen pixels, divided by the edge's ramp width
// |cos| + |sin|, so edges ramp over |cos| + |sin| pixels at any angle, rotation or perspective.
// The axis ramp (Lengyel's original) ramps one pixel along each ray instead, sharper on angled
// edges. The scale is floored so a crossing contributes at most 2 pixels behind the sample, which
// the early exit below relies on.
const float SLUG_AA_SCALE_FLOOR = 0.25;

// tangent: em-space curve direction at the crossing; n = (tangent.y, -tangent.x) is its normal.
// The edge's offset along the ray is n.axis * r em, and one screen pixel step changes it by
// n . emJacobian[0] and n . emJacobian[1]. across holds the loop-invariant part of that (see
// slug_RampAcross()), already multiplied by the ray's pixels per em.
float slug_RampScale(vec2 tangent, vec4 across, bool horizontal) {
	float sum = abs(dot(tangent, across.xy)) + abs(dot(tangent, across.zw));
	return sum > 0.0 ? max(SLUG_AA_SCALE_FLOOR, abs(horizontal ? tangent.y : tangent.x) / sum) : 1.0;
}

// n . v = tangent.y * v.x - tangent.x * v.y, for both Jacobian columns.
vec4 slug_RampAcross(mat2 emJacobian, float pixelsPerEm) {
	return vec4(-emJacobian[0].y, emJacobian[0].x, -emJacobian[1].y, emJacobian[1].x) * pixelsPerEm;
}

// The axis ramp reads only frag.emJacobian's 1 / (|dx| + |dy|), which is 1 / fwidth(em).
float slug_Render(slug_Shape shape, slug_Fragment frag) {
	vec2 pixelsPerEm = 1.0 / (abs(frag.emJacobian[0]) + abs(frag.emJacobian[1]));
	float reach = u_aaAxis ? 0.5 : 0.5 / SLUG_AA_SCALE_FLOOR;
	vec4 hAcross = slug_RampAcross(frag.emJacobian, pixelsPerEm.x);
	vec4 vAcross = slug_RampAcross(frag.emJacobian, pixelsPerEm.y);

	// O(1) band index via indirection tables (2 fetches per axis).
	int bandY = slug_BandY(shape, frag.renderCoord);
	int bandX = slug_BandX(shape, frag.renderCoord);

	// Horizontal bands -- headers at shape.glyphLoc + 2*IS + bandY
	float xcov = 0.0, xwgt = 0.0;
	uvec2 hbandData = texelFetch(
		u_bandTexture,
		ivec2(shape.glyphLoc.x + 2 * SLUG_INDIRECTION_SIZE + bandY, shape.glyphLoc.y),
		0
	).xy;

	for(int ci = 0; ci < int(hbandData.x); ci++) {
		// Re-derive this fetch's row every iteration (instead of computing hbandLoc once
		// and flat-adding ci to its X) so a band's curve-index list can span more than one
		// texture row -- removes the old "count > texWidth" hard limit on shape complexity.
		// Costs up to ~10us on complex scenes vs. the single-fetch version; worth it.
		ivec2 hbandLoc = slug_CalcBandLoc(shape.glyphLoc, hbandData.y + uint(ci));
		ivec2 curveLoc = ivec2(texelFetch(u_bandTexture, hbandLoc, 0).xy);
		vec4 p12 = texelFetch(u_curveTexture, curveLoc, 0) -
			vec4(frag.renderCoord, frag.renderCoord);

		// Same re-derive-per-fetch pattern as slug_CalcBandLoc above, now applied to
		// a curve's own second texel -- needed once packTextures() (slughorn.cpp) started
		// sharing texels between connected curves (Lengyel's Slug convention: a chain of N
		// connected curves costs N+1 texels instead of 2N), which packs densely with no
		// per-curve row alignment. Adds a handful of ALU ops per curve iteration; negligible
		// next to the texture fetch and sqrt-based polynomial solve already in this loop.
		// Shipped as the default (no opt-in flag) -- lossless, and verified bit-identical
		// against the pre-sharing renderer at real CJK-atlas scale.
		vec2 p3 = texelFetch(u_curveTexture, slug_CalcCurveLoc(curveLoc, 1), 0).xy -
			frag.renderCoord;

		if(max(max(p12.x, p12.z), p3.x) * pixelsPerEm.x < -reach) break;

		uint code = slug_CalcRootCode(p12.y, p12.w, p3.y);
		if(code != 0u) {
			vec4 tangents;
			vec2 r = slug_SolveHorizPoly(p12, p3, tangents) * pixelsPerEm.x;
			// The weights keep the unscaled distance, so a ray nearly parallel to an edge stays down-weighted.
			vec2 rc = u_aaAxis ? r : r * vec2(slug_RampScale(tangents.xy, hAcross, true), slug_RampScale(tangents.zw, hAcross, true));
			if((code & 1u) != 0u) { xcov += clamp(rc.x + 0.5, 0.0, 1.0); xwgt = max(xwgt, clamp(1.0 - abs(r.x) * 2.0, 0.0, 1.0)); }
			if(code > 1u) { xcov -= clamp(rc.y + 0.5, 0.0, 1.0); xwgt = max(xwgt, clamp(1.0 - abs(r.y) * 2.0, 0.0, 1.0)); }
		}
	}

	// Vertical bands -- headers at shape.glyphLoc + 2*IS + numHBands + bandX
	float ycov = 0.0, ywgt = 0.0;
	uvec2 vbandData = texelFetch(
		u_bandTexture,
		ivec2(
			shape.glyphLoc.x + 2 * SLUG_INDIRECTION_SIZE + shape.bandMax.y + 1 + bandX,
			shape.glyphLoc.y
		),
		0
	).xy;

	for(int ci = 0; ci < int(vbandData.x); ci++) {
		// See the matching comment in the horizontal-band loop above.
		ivec2 vbandLoc = slug_CalcBandLoc(shape.glyphLoc, vbandData.y + uint(ci));
		ivec2 curveLoc = ivec2(texelFetch(u_bandTexture, vbandLoc, 0).xy);
		vec4 p12 = texelFetch(u_curveTexture, curveLoc, 0) -
			vec4(frag.renderCoord, frag.renderCoord);

		// See the matching endpoint-sharing tradeoff comment in the horizontal-band loop above.
		vec2 p3 = texelFetch(u_curveTexture, slug_CalcCurveLoc(curveLoc, 1), 0).xy -
			frag.renderCoord;

		if(max(max(p12.y, p12.w), p3.y) * pixelsPerEm.y < -reach) break;

		uint code = slug_CalcRootCode(p12.x, p12.z, p3.x);
		if(code != 0u) {
			vec4 tangents;
			vec2 r = slug_SolveVertPoly(p12, p3, tangents) * pixelsPerEm.y;
			vec2 rc = u_aaAxis ? r : r * vec2(slug_RampScale(tangents.xy, vAcross, false), slug_RampScale(tangents.zw, vAcross, false));
			if((code & 1u) != 0u) { ycov -= clamp(rc.x + 0.5, 0.0, 1.0); ywgt = max(ywgt, clamp(1.0 - abs(r.x) * 2.0, 0.0, 1.0)); }
			if(code > 1u) { ycov += clamp(rc.y + 0.5, 0.0, 1.0); ywgt = max(ywgt, clamp(1.0 - abs(r.y) * 2.0, 0.0, 1.0)); }
		}
	}

	return slug_CalcCoverage(xcov, ycov, xwgt, ywgt);
}

// ---------------------------------------------------------------------------
// Centerline strokes; mirrors slughorn::render::closestOnCurve()/distanceToCurve() and
// Sampler::_renderStroke().
// ---------------------------------------------------------------------------

// B(t) = p1 + 2t * a + t^2 * c, relative to the origin.
vec2 slug_PointAt(vec2 p1, vec2 a, vec2 c, float t) {
	return p1 + t * (2.0 * a + t * c);
}

// The point of the quadratic p1, p2, p3 (points already relative to the pixel) nearest the origin,
// as a vector from the origin: its length is the distance, and its negation over that length is the
// distance's gradient. The nearest point solves B(t) . B'(t) = 0:
//
//     (c . c) t^3 + 3 (a . c) t^2 + (2 (a . a) + p1 . c) t + p1 . a = 0
//
// with a = p2 - p1 and c = p1 - 2 * p2 + p3. Its real roots clamped to [0, 1], plus both
// endpoints (round caps), are the candidates.
vec2 slug_ClosestOnCurve(vec2 p1, vec2 p2, vec2 p3) {
	vec2 a = p2 - p1;
	vec2 c = p1 - 2.0 * p2 + p3;
	float cc = dot(c, c);
	float aa = dot(a, a);

	// Degenerate: a segment p1 -> p1 + 2a (or a single point when a is also zero).
	if(cc <= 1e-12 * aa || cc == 0.0) {
		vec2 d = 2.0 * a;
		float len2 = dot(d, d);
		float t = len2 > 0.0 ? clamp(-dot(p1, d) / len2, 0.0, 1.0) : 0.0;

		return p1 + t * d;
	}

	// Monic cubic t^3 + ma t^2 + mb t + mk, then depressed with t = u - ma / 3: u^3 + p u + q = 0.
	float ma = 3.0 * dot(a, c) / cc;
	float mb = (2.0 * aa + dot(p1, c)) / cc;
	float mk = dot(p1, a) / cc;
	float p = mb - ma * ma / 3.0;
	float q = 2.0 * ma * ma * ma / 27.0 - ma * mb / 3.0 + mk;
	float shift = -ma / 3.0;
	float disc = q * q / 4.0 + p * p * p / 27.0;
	vec2 best = p1;
	vec2 end = slug_PointAt(p1, a, c, 1.0);

	if(dot(end, end) < dot(best, best)) best = end;

	if(disc > 0.0) {
		// One real root. The cube root takes the sign that adds like signs (no cancellation); the
		// other term is -p / (3 * w).
		float s = sqrt(disc);
		float h = q >= 0.0 ? -q / 2.0 - s : -q / 2.0 + s;
		float w = sign(h) * pow(abs(h), 1.0 / 3.0);
		float u = w != 0.0 ? w - p / (3.0 * w) : 0.0;
		vec2 b = slug_PointAt(p1, a, c, clamp(u + shift, 0.0, 1.0));

		if(dot(b, b) < dot(best, best)) best = b;
	}

	else {
		// Three real roots (p <= 0): the trigonometric form.
		float m = 2.0 * sqrt(max(-p / 3.0, 0.0));
		float arg = m > 0.0 ? clamp(3.0 * q / (p * m), -1.0, 1.0) : 0.0;
		float theta = acos(arg) / 3.0;
		const float third = 2.0943951; // 2 * pi / 3

		for(int i = 0; i < 3; i++) {
			float u = m * cos(theta - float(i) * third);
			vec2 b = slug_PointAt(p1, a, c, clamp(u + shift, 0.0, 1.0));

			if(dot(b, b) < dot(best, best)) best = b;
		}
	}

	return best;
}

// Distance from the origin to the quadratic p1, p2, p3 (points already relative to the pixel).
float slug_DistanceToCurve(vec2 p1, vec2 p2, vec2 p3) {
	return length(slug_ClosestOnCurve(p1, p2, p3));
}

// A stroke shape's curves are a centerline; a point is covered within radius em of the nearest
// one. Coverage ramps linearly over one pixel centered on that boundary, the pixel's em size taken
// as the mean of its two axes.
//
// The builder files each curve in every band within radius of it, so the pixel's h-band and its
// v-band each hold every curve that can reach it, and the shorter list is walked. Lists are sorted
// by descending max x (h-bands) / max y (v-bands), so once a curve's max is farther behind the
// pixel than the radius plus a pixel, no later curve can reach it either.
//
// The ramp reaches half a pixel past radius but the band padding is only radius, so every band of
// the walked axis within half a pixel of the point is walked; a curve seen twice cannot change
// the minimum.
//
// out distance: the em distance to the nearest centerline curve (the minimum above), or 1e30 when
// no curve was within reach (such a fragment's coverage is 0).
float slug_RenderStroke(slug_Shape shape, slug_Fragment frag, float radius, out float distance) {
	vec2 emsPerPixel = abs(frag.emJacobian[0]) + abs(frag.emJacobian[1]);
	float emPerPixel = max(0.5 * (emsPerPixel.x + emsPerPixel.y), 1e-12);

	int bandY = slug_BandY(shape, frag.renderCoord);
	int bandX = slug_BandX(shape, frag.renderCoord);
	int hHeaders = shape.glyphLoc.x + 2 * SLUG_INDIRECTION_SIZE;
	int vHeaders = hHeaders + shape.bandMax.y + 1;
	uint hcount = texelFetch(u_bandTexture, ivec2(hHeaders + bandY, shape.glyphLoc.y), 0).x;
	uint vcount = texelFetch(u_bandTexture, ivec2(vHeaders + bandX, shape.glyphLoc.y), 0).x;
	bool horizontal = hcount <= vcount;

	// The band axis is perpendicular to the sort axis: h-bands slice y, v-bands slice x.
	float coord = horizontal ? frag.renderCoord.y : frag.renderCoord.x;
	float bandScale = horizontal ? shape.bandTransform.y : shape.bandTransform.x;
	float bandOffset = horizontal ? shape.bandTransform.w : shape.bandTransform.z;
	int indir = shape.glyphLoc.x + (horizontal ? 0 : SLUG_INDIRECTION_SIZE);
	int headers = horizontal ? hHeaders : vHeaders;
	float fringe = 0.5 * emPerPixel;
	int qFirst = clamp(int((coord - fringe) * bandScale + bandOffset), 0, SLUG_INDIRECTION_SIZE - 1);
	int qLast = clamp(int((coord + fringe) * bandScale + bandOffset), 0, SLUG_INDIRECTION_SIZE - 1);
	int first = int(texelFetch(u_bandTexture, ivec2(indir + qFirst, shape.glyphLoc.y), 0).r);
	int last = int(texelFetch(u_bandTexture, ivec2(indir + qLast, shape.glyphLoc.y), 0).r);

	// Curve points are taken relative to the pixel, so the cutoff is relative too.
	float cutoff = -radius - emPerPixel;
	float d = 1e30;

	for(int band = first; band <= last; band++) {
		uvec2 bandData = texelFetch(u_bandTexture, ivec2(headers + band, shape.glyphLoc.y), 0).xy;

		for(int ci = 0; ci < int(bandData.x); ci++) {
			ivec2 bandLoc = slug_CalcBandLoc(shape.glyphLoc, bandData.y + uint(ci));
			ivec2 curveLoc = ivec2(texelFetch(u_bandTexture, bandLoc, 0).xy);
			vec4 p12 = texelFetch(u_curveTexture, curveLoc, 0) -
				vec4(frag.renderCoord, frag.renderCoord);
			vec2 p3 = texelFetch(u_curveTexture, slug_CalcCurveLoc(curveLoc, 1), 0).xy -
				frag.renderCoord;
			float maxCoord = horizontal ? max(max(p12.x, p12.z), p3.x) : max(max(p12.y, p12.w), p3.y);

			if(maxCoord < cutoff) break;

			d = min(d, slug_DistanceToCurve(p12.xy, p12.zw, p3));
		}
	}

	distance = d;

	return clamp((radius - d) / emPerPixel + 0.5, 0.0, 1.0);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
void main() {
	slug_Shape shape = slug_Shape(v_bandTransform, ivec2(v_shapeData.xy), ivec2(v_shapeData.zw));

	// Taken here, before any branch or discard: derivatives need all four pixels of the 2x2 quad.
	slug_Fragment frag = slug_Fragment(v_emCoord, mat2(dFdx(v_emCoord), dFdy(v_emCoord)));

	// The shape's kind picks the method: a stroke radius means its curves are a centerline.
	float strokeDistance = -1.0;
	float fill = v_strokeRadius > 0.0
		? slug_RenderStroke(shape, frag, v_strokeRadius, strokeDistance)
		: slug_Render(shape, frag)
	;

	if(fill < 0.001) discard;

	fragColor = vec4(v_color.rgb, fill * v_color.a);
}
)";

// ============================================================================
// GL helpers
// ============================================================================

static GLuint compileShader(GLenum type, const char* src) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, nullptr);
	glCompileShader(s);

	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);

	if(!ok) {
		char log[2048];

		glGetShaderInfoLog(s, sizeof(log), nullptr, log);

		std::fprintf(stderr, "Shader compile error:\n%s\n", log);
		std::exit(1);
	}

	return s;
}

static GLuint linkProgram(GLuint vert, GLuint frag) {
	GLuint p = glCreateProgram();
	glAttachShader(p, vert);
	glAttachShader(p, frag);
	glLinkProgram(p);

	GLint ok = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);

	if(!ok) {
		char log[2048];
		glGetProgramInfoLog(p, sizeof(log), nullptr, log);
		std::fprintf(stderr, "Program link error:\n%s\n", log);
		std::exit(1);
	}

	return p;
}

// Upload a slughorn::Atlas::TextureData buffer to a new GL texture.
// Returns the GL texture object name.
static GLuint uploadSlugTexture(const slughorn::Atlas::TextureData& td) {
	GLuint tex = 0;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);

	// Slug textures are fetched with texelFetch -- no filtering needed.
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	if(td.format == slughorn::Atlas::TextureData::Format::RGBA32F) {
		glTexImage2D(
			GL_TEXTURE_2D, 0,
			GL_RGBA32F,
			(GLsizei)td.width, (GLsizei)td.height, 0,
			GL_RGBA, GL_FLOAT,
			td.bytes.data()
		);
	} else if(td.format == slughorn::Atlas::TextureData::Format::RGBA16F) {
		// Curve texture. Bytes are already packed as half-floats by Atlas::packTextures();
		// GL_HALF_FLOAT tells GL to upload them as-is, not to convert from GL_FLOAT.
		glTexImage2D(
			GL_TEXTURE_2D, 0,
			GL_RGBA16F,
			(GLsizei)td.width, (GLsizei)td.height, 0,
			GL_RGBA, GL_HALF_FLOAT,
			td.bytes.data()
		);
	} else if(td.format == slughorn::Atlas::TextureData::Format::RG16UI) {
		// Band texture (current default). B/A are never consumed by the shader (which only
		// ever reads .xy), so this is lossless, not a tradeoff like RGBA16F above.
		glTexImage2D(
			GL_TEXTURE_2D, 0,
			GL_RG16UI,
			(GLsizei)td.width, (GLsizei)td.height, 0,
			GL_RG_INTEGER, GL_UNSIGNED_SHORT,
			td.bytes.data()
		);
	} else {
		// RGBA16UI -- legacy band texture format, read-compat only (a .slug/.slugb serialized
		// before 2026-08-29 can still deserialize into this format).
		glTexImage2D(
			GL_TEXTURE_2D, 0,
			GL_RGBA16UI,
			(GLsizei)td.width, (GLsizei)td.height, 0,
			GL_RGBA_INTEGER, GL_UNSIGNED_SHORT,
			td.bytes.data()
		);
	}

	glBindTexture(GL_TEXTURE_2D, 0);
	return tex;
}

// ============================================================================
// Tiny orthographic matrix (column-major, matching GLSL mat4 layout)
//
// Maps [left,right] x [bottom,top] x [near,far] -> NDC.
// No GLM required.
// ============================================================================
static void orthoMatrix(
	float left, float right,
	float bottom, float top,
	float near_, float far_,
	float out[16]
) {
	std::memset(out, 0, 64);

	out[0] = 2.0f / (right - left);
	out[5] = 2.0f / (top - bottom);
	out[10] = -2.0f / (far_ - near_);
	out[12] = -(right + left) / (right - left);
	out[13] = -(top + bottom) / (top - bottom);
	out[14] = -(far_ + near_) / (far_ - near_);
	out[15] = 1.0f;
}

struct Vec3 {
	float x, y, z;
};

static Vec3 operator+(const Vec3& a, const Vec3& b) {
	return {a.x + b.x, a.y + b.y, a.z + b.z};
}

static Vec3 operator-(const Vec3& a, const Vec3& b) {
	return {a.x - b.x, a.y - b.y, a.z - b.z};
}

static Vec3 operator*(const Vec3& v, float s) {
	return {v.x * s, v.y * s, v.z * s};
}

static float dot(const Vec3& a, const Vec3& b) {
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

static Vec3 cross(const Vec3& a, const Vec3& b) {
	return {
		a.y * b.z - a.z * b.y,
		a.z * b.x - a.x * b.z,
		a.x * b.y - a.y * b.x
	};
}

static Vec3 normalize(const Vec3& v) {
	const float len = std::sqrt(dot(v, v));

	if(len <= 1e-6f) return {0.0f, 0.0f, 0.0f};

	return {v.x / len, v.y / len, v.z / len};
}

static void perspectiveMatrix(float fovyRadians, float aspect, float near_, float far_, float out[16]) {
	std::memset(out, 0, 64);

	const float f = 1.0f / std::tan(fovyRadians * 0.5f);

	out[0] = f / aspect;
	out[5] = f;
	out[10] = (far_ + near_) / (near_ - far_);
	out[11] = -1.0f;
	out[14] = (2.0f * far_ * near_) / (near_ - far_);
}

static void lookAtMatrix(const Vec3& eye, const Vec3& center, const Vec3& up, float out[16]) {
	const Vec3 f = normalize(center - eye);
	const Vec3 s = normalize(cross(f, up));
	const Vec3 u = cross(s, f);

	std::memset(out, 0, 64);

	out[0] = s.x;
	out[1] = u.x;
	out[2] = -f.x;

	out[4] = s.y;
	out[5] = u.y;
	out[6] = -f.y;

	out[8] = s.z;
	out[9] = u.z;
	out[10] = -f.z;

	out[12] = -dot(s, eye);
	out[13] = -dot(u, eye);
	out[14] = dot(f, eye);
	out[15] = 1.0f;
}

static void multiplyMatrix4(const float a[16], const float b[16], float out[16]) {
	float tmp[16];

	for(int c = 0; c < 4; c++) {
		for(int r = 0; r < 4; r++) {
			tmp[c * 4 + r] =
				a[0 * 4 + r] * b[c * 4 + 0] +
				a[1 * 4 + r] * b[c * 4 + 1] +
				a[2 * 4 + r] * b[c * 4 + 2] +
				a[3 * 4 + r] * b[c * 4 + 3];
		}
	}

	std::memcpy(out, tmp, sizeof(tmp));
}

struct ViewState {
	Vec3 target = {2.0f, 0.3f, 0.0f};
	float yaw = 0.0f;
	float pitch = 0.0f;
	float distance = 5.0f;
	bool usePerspective = true;
	bool aaAxis = false;

	bool leftDragging = false;
	bool rightDragging = false;
	double lastCursorX = 0.0;
	double lastCursorY = 0.0;

	void reset() {
		target = {2.0f, 0.3f, 0.0f};
		yaw = 0.0f;
		pitch = 0.0f;
		distance = 5.0f;
		usePerspective = true;
		leftDragging = false;
		rightDragging = false;
		lastCursorX = 0.0;
		lastCursorY = 0.0;
	}
};

static Vec3 orbitCameraPosition(const ViewState& view) {
	const float cp = std::cos(view.pitch);
	const float sp = std::sin(view.pitch);
	const float sy = std::sin(view.yaw);
	const float cy = std::cos(view.yaw);

	return {
		view.target.x + view.distance * cp * sy,
		view.target.y + view.distance * sp,
		view.target.z + view.distance * cp * cy
	};
}

// ============================================================================
// Vertex layout (mirrors ShapeDrawable::compile() exactly)
//
// location 0: position vec3
// location 1: color vec4
// location 2: emCoord vec4 (.xy = em-space, .zw = true [0,1] UV)
// location 3: bandTransform vec4 (bandScaleX/Y, bandOffsetX/Y)
// location 4: shapeData vec4 (bandTexX/Y, bandMaxX/Y)
// location 5: effectId float (unused here, carried for forward-compat)
// location 6: strokeRadius float (Shape::strokeRadius; > 0 = centerline stroke)
// ============================================================================
struct Vertex {
	float position[3];
	float color[4];
	float emCoord[4];
	float bandTransform[4];
	float shapeData[4];
	float effectId;
	float strokeRadius;
};

// Build the interleaved vertex + index arrays from a set of slughorn Layers.
// This is a direct port of ShapeDrawable::compile() with OSG types replaced
// by plain std::vectors.
static void buildMesh(
	const slughorn::Atlas& atlas,
	const std::vector<slughorn::Layer>& layers,
	std::vector<Vertex>& outVerts,
	std::vector<unsigned short>& outIndices
) {
	// This minimal example pads the quad locally at bake time for AA fringe room. That is a
	// simplification: computeQuad() itself always returns the TRUE authored quad (no padding,
	// ever), and a full renderer (see osgSlug's SHADER_VERT) computes this margin live in the
	// vertex stage at pixel scale instead of baking an em-space constant.
	static constexpr float SLUG_EXPAND = 0.01f;

	unsigned short base = 0;

	for(const auto& layer : layers) {
		const auto shape = atlas.getShape(layer.key);

		if(!shape) continue;

		const slughorn::Quad q = shape->computeQuad(layer.transform, layer.scale);

		const float e = SLUG_EXPAND * (float)layer.scale;
		const float x0 = (float)q.x0 - e, y0 = (float)q.y0 - e;
		const float x1 = (float)q.x1 + e, y1 = (float)q.y1 + e;

		// em-space corners (same expand as quad, same pattern as ShapeDrawable)
		const float emX0 = (float)shape->bearing.x - SLUG_EXPAND;
		const float emY0 = (float)(shape->bearing.y - shape->height) - SLUG_EXPAND;
		const float emX1 = (float)(shape->bearing.x + shape->width) + SLUG_EXPAND;
		const float emY1 = (float)shape->bearing.y + SLUG_EXPAND;

		const float bx[4] = {
			(float)shape->bandScaleX, (float)shape->bandScaleY,
			(float)shape->bandOffsetX, (float)shape->bandOffsetY
		};

		const float sd[4] = {
			(float)shape->bandTexX, (float)shape->bandTexY,
			(float)shape->bandMaxX, (float)shape->bandMaxY
		};
		const float col[4] = {
			(float)layer.color.r, (float)layer.color.g,
			(float)layer.color.b, (float)layer.color.a
		};
		const float eid = (float)layer.effectId;

		// Four corners: BL, BR, TR, TL (same winding as ShapeDrawable)
		const float positions[4][3] = {
			{x0, y0, 0.0f},
			{x1, y0, 0.0f},
			{x1, y1, 0.0f},
			{x0, y1, 0.0f}
		};
		const float emCoords[4][4] = {
			{emX0, emY0, 0.0f, 0.0f},
			{emX1, emY0, 1.0f, 0.0f},
			{emX1, emY1, 1.0f, 1.0f},
			{emX0, emY1, 0.0f, 1.0f}
		};

		for(int i = 0; i < 4; i++) {
			Vertex v;
			std::memcpy(v.position, positions[i], sizeof(v.position));
			std::memcpy(v.color, col, sizeof(v.color));
			std::memcpy(v.emCoord, emCoords[i], sizeof(v.emCoord));
			std::memcpy(v.bandTransform, bx, sizeof(v.bandTransform));
			std::memcpy(v.shapeData, sd, sizeof(v.shapeData));
			v.effectId = eid;
			v.strokeRadius = (float)shape->strokeRadius;
			outVerts.push_back(v);
		}

		outIndices.push_back(base + 0);
		outIndices.push_back(base + 1);
		outIndices.push_back(base + 2);
		outIndices.push_back(base + 0);
		outIndices.push_back(base + 2);
		outIndices.push_back(base + 3);

		base += 4;
	}
}

// ============================================================================
// GLFW callbacks
// ============================================================================

static void onGlfwError(int code, const char* msg) {
	std::fprintf(stderr, "GLFW error %d: %s\n", code, msg);
}

static void onKey(GLFWwindow* win, int key, int /*scancode*/, int action, int /*mods*/) {
	ViewState* view = static_cast<ViewState*>(glfwGetWindowUserPointer(win));

	if(key == GLFW_KEY_ESCAPE && action == GLFW_PRESS)
		glfwSetWindowShouldClose(win, GLFW_TRUE);

	if(!view || action != GLFW_PRESS) return;

	if(key == GLFW_KEY_P) view->usePerspective = !view->usePerspective;
	if(key == GLFW_KEY_R) view->reset();

	if(key == GLFW_KEY_A) {
		view->aaAxis = !view->aaAxis;

		std::printf("AA ramp: %s\n", view->aaAxis ? "axis" : "edge");
	}
}

static void onMouseButton(GLFWwindow* win, int button, int action, int /*mods*/) {
	ViewState* view = static_cast<ViewState*>(glfwGetWindowUserPointer(win));

	if(!view) return;

	if(button == GLFW_MOUSE_BUTTON_LEFT) view->leftDragging = (action == GLFW_PRESS);
	if(button == GLFW_MOUSE_BUTTON_RIGHT) view->rightDragging = (action == GLFW_PRESS);

	double x = 0.0, y = 0.0;
	glfwGetCursorPos(win, &x, &y);
	view->lastCursorX = x;
	view->lastCursorY = y;
}

static void onCursorPos(GLFWwindow* win, double x, double y) {
	ViewState* view = static_cast<ViewState*>(glfwGetWindowUserPointer(win));

	if(!view) return;

	const float dx = static_cast<float>(x - view->lastCursorX);
	const float dy = static_cast<float>(y - view->lastCursorY);

	view->lastCursorX = x;
	view->lastCursorY = y;

	if(view->leftDragging) {
		view->yaw -= dx * 0.01f;
		view->pitch += dy * 0.01f;

		const float limit = 1.45f;
		if(view->pitch > limit) view->pitch = limit;
		if(view->pitch < -limit) view->pitch = -limit;
	}

	if(view->rightDragging) {
		int fbW = 1, fbH = 1;
		glfwGetFramebufferSize(win, &fbW, &fbH);

		const Vec3 eye = orbitCameraPosition(*view);
		const Vec3 forward = normalize(view->target - eye);
		Vec3 right = normalize(cross(forward, {0.0f, 1.0f, 0.0f}));
		Vec3 up = normalize(cross(right, forward));

		if(dot(right, right) <= 1e-6f) right = {1.0f, 0.0f, 0.0f};
		if(dot(up, up) <= 1e-6f) up = {0.0f, 1.0f, 0.0f};

		float worldPerPixel = 0.0f;
		if(view->usePerspective) {
			const float fovy = 45.0f * 3.14159265f / 180.0f;
			worldPerPixel = 2.0f * view->distance * std::tan(fovy * 0.5f) / float(std::max(fbH, 1));
		} else {
			worldPerPixel = 2.0f * (0.5f / view->distance + 0.15f) / float(std::max(fbH, 1));
		}

		view->target = view->target - right * (dx * worldPerPixel) + up * (dy * worldPerPixel);
	}
}

static void onScroll(GLFWwindow* win, double /*xoffset*/, double yoffset) {
	ViewState* view = static_cast<ViewState*>(glfwGetWindowUserPointer(win));

	if(!view) return;

	const float zoom = std::exp(-static_cast<float>(yoffset) * 0.12f);
	view->distance *= zoom;

	if(view->distance < 0.35f) view->distance = 0.35f;
	if(view->distance > 1000000.0f) view->distance = 1000000.0f;
}

// ============================================================================
// main
// ============================================================================

int main(int argc, char** argv) {
	if(argc < 2) {
		std::fprintf(stderr, "Usage: %s <font.ttf> [--curve-precision 16|32] [--strokes]\n", argv[0]);
		std::fprintf(stderr,
			"  --curve-precision: curve texture float precision (DEFAULT 32). 16 halves\n"
			"    curve-texture memory but is a real precision tradeoff -- can visibly\n"
			"    degrade shape edges under heavy zoom.\n"
		);
		return 1;
	}

	std::string curvePrecision = "32";
	bool strokes = false;

	for(int i = 2; i < argc - 1; i++) {
		if(std::string(argv[i]) == "--curve-precision") curvePrecision = argv[i + 1];
	}

	for(int i = 2; i < argc; i++) {
		if(std::string(argv[i]) == "--strokes") strokes = true;
	}

	if(curvePrecision != "16" && curvePrecision != "32") {
		std::fprintf(stderr, "Invalid --curve-precision: %s (expected 16 or 32)\n", curvePrecision.c_str());
		return 1;
	}

	// ------------------------------------------------------------------------
	// 1. Load font glyphs for "slughorn" into the Atlas
	// ------------------------------------------------------------------------
	slughorn::Atlas atlas;

	if(curvePrecision == "16")
		atlas.setCurveTextureFormat(slughorn::Atlas::TextureData::Format::RGBA16F);

	// Renders piped stdin instead of the default "slughorn" wordmark, e.g. `echo kK | ...`.
	// isatty() guards against blocking forever waiting for input when nothing is piped
	// (an interactive terminal with no redirection).
	std::string text = "slughorn";

	if(!isatty(fileno(stdin))) {
		std::string piped(
			(std::istreambuf_iterator<char>(std::cin)),
			std::istreambuf_iterator<char>()
		);

		while(!piped.empty() && (piped.back() == '\n' || piped.back() == '\r')) piped.pop_back();

		if(!piped.empty()) text = piped;
	}

	std::vector<uint32_t> codepoints;

	for(unsigned char ch : text)
		codepoints.push_back(static_cast<uint32_t>(ch));

	slughorn::freetype::LoadConfig config;
	const size_t loaded = slughorn::freetype::loadFontGlyphs(argv[1], codepoints, atlas, &config);

	if(loaded == 0) {
		std::fprintf(stderr, "Failed to load any glyphs from: %s\n", argv[1]);
		return 1;
	}

	// Centerline strokes: centerline curves committed with a strokeRadius instead of an outline.
	if(strokes) {
		slughorn::Atlas::ShapeInfo scurve;
		slughorn::CurveDecomposer scurvePath(scurve.curves);

		scurvePath.moveTo({0.2_cv, 0.85_cv});
		scurvePath.quadTo({0.1_cv, 0.5_cv}, {0.5_cv, 0.5_cv});
		scurvePath.quadTo({0.9_cv, 0.5_cv}, {0.8_cv, 0.15_cv});

		scurve.strokeRadius = 0.04_cv;

		atlas.addShape(slughorn::Key("scurve"), scurve);

		slughorn::Atlas::ShapeInfo zigzag;
		slughorn::CurveDecomposer zigzagPath(zigzag.curves);

		zigzagPath.moveTo({0_cv, 0_cv});

		for(size_t i = 1; i <= 20; i++) zigzagPath.lineTo({cv(i) / 20_cv, i % 2 ? 0.5_cv : 0_cv});

		zigzag.strokeRadius = 0.02_cv;

		atlas.addShape(slughorn::Key("zigzag"), zigzag);
	}

	atlas.build();

	// ------------------------------------------------------------------------
	// 2. Lay out "slughorn" -- one Layer per visible glyph, advancing the cursor
	//    by each glyph's advance width. Layout follows the osgSlug Text convention:
	//    transform is em-space offset (cursor / fontSize), scale is world em size.
	// ------------------------------------------------------------------------
	std::vector<slughorn::Layer> layers;

	const float fontSize = 1.0f;
	float cursorX = 0.0f;

	for(unsigned char ch : text) {
		const uint32_t key = static_cast<uint32_t>(ch);
		const auto shape = atlas.getShape(key);

		if(!shape) {
			cursorX += 0.5f * fontSize;
			continue;
		}

		if(float(shape->width) < 1e-6f || float(shape->height) < 1e-6f) {
			cursorX += float(shape->advance) * fontSize;
			continue;
		}

		slughorn::Layer layer;
		layer.key = key;
		layer.color = {1.0f, 1.0f, 1.0f, 1.0f};
		layer.transform = slughorn::Transform{
			.x = cv(cursorX / fontSize),
			.y = 0_cv
		};
		layer.scale = cv(fontSize);
		layers.push_back(layer);

		cursorX += float(shape->advance) * fontSize;
	}

	// The stroke shapes sit one em below the baseline, left to right.
	if(strokes) {
		slughorn::Layer scurveLayer;
		scurveLayer.key = slughorn::Key("scurve");
		scurveLayer.color = {1.0f, 0.6f, 0.2f, 1.0f};
		scurveLayer.transform = slughorn::Transform{.x = 0_cv, .y = -1.1_cv};
		scurveLayer.scale = cv(fontSize);
		layers.push_back(scurveLayer);

		slughorn::Layer zigzagLayer;
		zigzagLayer.key = slughorn::Key("zigzag");
		zigzagLayer.color = {0.3f, 0.7f, 1.0f, 1.0f};
		zigzagLayer.transform = slughorn::Transform{.x = 1.2_cv, .y = -0.85_cv};
		zigzagLayer.scale = cv(fontSize);
		layers.push_back(zigzagLayer);
	}

	// ------------------------------------------------------------------------
	// 3. Build interleaved mesh
	// ------------------------------------------------------------------------
	std::vector<Vertex> verts;
	std::vector<unsigned short> indices;

	buildMesh(atlas, layers, verts, indices);

	if(verts.empty()) {
		std::fprintf(stderr, "No geometry produced -- check Atlas build.\n");
		return 1;
	}

	// ------------------------------------------------------------------------
	// 4. GLFW + GL context
	// ------------------------------------------------------------------------
	glfwSetErrorCallback(onGlfwError);

	if(!glfwInit()) {
		std::fprintf(stderr, "glfwInit failed\n");

		return 1;
	}

	glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
	glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
	glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

#ifdef __APPLE__
	glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif

	GLFWwindow* window = glfwCreateWindow(800, 600, "slughorn", nullptr, nullptr);

	if(!window) {
		std::fprintf(stderr, "glfwCreateWindow failed\n");

		glfwTerminate();

		return 1;
	}

	ViewState view;

	std::printf("Controls:\n");
	std::printf("  Left drag   orbit\n");
	std::printf("  Right drag  pan\n");
	std::printf("  Wheel       zoom\n");
	std::printf("  P           toggle perspective/ortho\n");
	std::printf("  A           toggle AA ramp edge/axis\n");
	std::printf("  R           reset view\n");
	std::printf("  Esc         quit\n");

	glfwSetWindowUserPointer(window, &view);
	glfwSetKeyCallback(window, onKey);
	glfwSetMouseButtonCallback(window, onMouseButton);
	glfwSetCursorPosCallback(window, onCursorPos);
	glfwSetScrollCallback(window, onScroll);
	glfwMakeContextCurrent(window);
	glfwSwapInterval(1); // vsync

	if(!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress)) {
		std::fprintf(stderr, "gladLoadGLLoader failed\n");

		return 1;
	}

	std::printf("OpenGL %s\n", glGetString(GL_VERSION));

	// ------------------------------------------------------------------------
	// 5. Upload Slug textures
	// ------------------------------------------------------------------------
	GLuint texCurve = uploadSlugTexture(atlas.getCurveTextureData());
	GLuint texBand = uploadSlugTexture(atlas.getBandTextureData());

	// ------------------------------------------------------------------------
	// 6. Compile shaders / link program
	// ------------------------------------------------------------------------
	GLuint vert = compileShader(GL_VERTEX_SHADER, k_VertSrc);
	GLuint frag = compileShader(GL_FRAGMENT_SHADER, k_FragSrc);
	GLuint program = linkProgram(vert, frag);

	glDeleteShader(vert);
	glDeleteShader(frag);

	// Uniform locations
	const GLint u_mvp = glGetUniformLocation(program, "u_mvp");
	const GLint u_time = glGetUniformLocation(program, "u_time");
	const GLint u_curveTexture = glGetUniformLocation(program, "u_curveTexture");
	const GLint u_bandTexture = glGetUniformLocation(program, "u_bandTexture");
	const GLint u_aaAxis = glGetUniformLocation(program, "u_aaAxis");

	glUseProgram(program);
	glUniform1i(u_curveTexture, 0); // texture unit 0
	glUniform1i(u_bandTexture, 1); // texture unit 1
	glUseProgram(0);

	// ------------------------------------------------------------------------
	// 7. Upload geometry to GPU (VAO / VBO / EBO)
	// ------------------------------------------------------------------------
	GLuint vao, vbo, ebo;
	glGenVertexArrays(1, &vao);
	glGenBuffers(1, &vbo);
	glGenBuffers(1, &ebo);

	glBindVertexArray(vao);

	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER,
		(GLsizeiptr)(verts.size() * sizeof(Vertex)),
		verts.data(),
		GL_STATIC_DRAW);

	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER,
		(GLsizeiptr)(indices.size() * sizeof(unsigned short)),
		indices.data(),
		GL_STATIC_DRAW);

	const GLsizei stride = (GLsizei)sizeof(Vertex);

	// location 0: position (vec3)
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, position));

	// location 1: color (vec4)
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, color));

	// location 2: emCoord (vec4: .xy = em-space, .zw = true [0,1] UV)
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, emCoord));

	// location 3: bandTransform (vec4)
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, bandTransform));

	// location 4: shapeData (vec4)
	glEnableVertexAttribArray(4);
	glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, shapeData));

	// location 5: effectId (float)
	glEnableVertexAttribArray(5);
	glVertexAttribPointer(5, 1, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, effectId));

	// location 6: strokeRadius (float)
	glEnableVertexAttribArray(6);
	glVertexAttribPointer(6, 1, GL_FLOAT, GL_FALSE, stride,
		(void*)offsetof(Vertex, strokeRadius));

	glBindVertexArray(0);

	// ------------------------------------------------------------------------
	// 8. GL state
	// ------------------------------------------------------------------------
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glClearColor(0.15f, 0.15f, 0.15f, 1.0f);

	// ------------------------------------------------------------------------
	// 9. Render loop
	// ------------------------------------------------------------------------
	while(!glfwWindowShouldClose(window)) {
		glfwPollEvents();

		int fbW, fbH;
		glfwGetFramebufferSize(window, &fbW, &fbH);
		glViewport(0, 0, fbW, fbH);
		glClear(GL_COLOR_BUFFER_BIT);

		const float aspect = (fbH > 0) ? (float)fbW / (float)fbH : 1.0f;
		const Vec3 eye = orbitCameraPosition(view);
		const Vec3 up = std::abs(std::cos(view.pitch)) < 0.05f
			? Vec3{0.0f, 0.0f, 1.0f}
			: Vec3{0.0f, 1.0f, 0.0f};

		float proj[16];
		if(view.usePerspective) {
			perspectiveMatrix(45.0f * 3.14159265f / 180.0f, aspect, 0.01f, 100.0f, proj);
		} else {
			// margin is added to the numerator, not after the divide, so it scales down
			// together with the rest as distance grows -- an additive-after-divide margin
			// would asymptote to a fixed floor and silently cap how far you can zoom in,
			// regardless of how high the distance clamp in onScroll() goes.
			const float margin = 0.15f;
			const float halfH = (0.5f + margin) / view.distance;
			const float halfW = halfH * aspect;
			orthoMatrix(-halfW, halfW, -halfH, halfH, -100.0f, 100.0f, proj);
		}

		float viewMatrix[16];
		lookAtMatrix(eye, view.target, up, viewMatrix);

		float mvp[16];
		multiplyMatrix4(proj, viewMatrix, mvp);

		const float t = (float)glfwGetTime();

		glUseProgram(program);
		glUniformMatrix4fv(u_mvp, 1, GL_FALSE, mvp);
		glUniform1f(u_time, t);
		glUniform1i(u_aaAxis, view.aaAxis ? 1 : 0);

		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, texCurve);

		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, texBand);

		glBindVertexArray(vao);
		glDrawElements(GL_TRIANGLES, (GLsizei)indices.size(), GL_UNSIGNED_SHORT, nullptr);
		glBindVertexArray(0);

		glUseProgram(0);

		glfwSwapBuffers(window);
	}

	// ------------------------------------------------------------------------
	// 10. Cleanup
	// ------------------------------------------------------------------------
	glDeleteVertexArrays(1, &vao);
	glDeleteBuffers(1, &vbo);
	glDeleteBuffers(1, &ebo);
	glDeleteTextures(1, &texCurve);
	glDeleteTextures(1, &texBand);
	glDeleteProgram(program);

	glfwDestroyWindow(window);
	glfwTerminate();

	return 0;
}
