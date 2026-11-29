#include "osgSlug/Drawable.hpp"

#include "Drawable/Util.hpp"

OSGSLUG_DISABLE_WARNINGS

#include <osg/BlendFunc>
#include <osg/Shader>

OSGSLUG_ENABLE_WARNINGS

namespace {

// Prepend `types` immediately after the #version directive in `src`; both are resolved, since
// `types` carries @slot@ tokens of its own.
osg::Shader* makeVertShader(const std::string& src, const std::string& rawTypes) {
	const std::string resolved = osgx::resolveShaderLibs(src);
	const std::string types = osgx::resolveShaderLibs(rawTypes);
	const auto vp = resolved.find("#version");
	const auto nl = (vp != std::string::npos) ? resolved.find('\n', vp) : std::string::npos;

	const std::string full = (nl != std::string::npos)
		? resolved.substr(0, nl + 1) + types + resolved.substr(nl + 1)
		: types + resolved
	;

	return osgx::cachedShader(osg::Shader::VERTEX, full);
}

}

namespace osgSlug {

// ================================================================================================
// Shader string constants
// ================================================================================================

const std::string Atlas::SHADER_ATLAS_TYPES = R"(
struct osgSlug_AtlasShapeData {
	vec4 bandTransform; // xy = bandScaleX/Y, zw = bandOffsetX/Y
	vec4 shapeData; // xy = glyphLoc (ivec2), zw = bandMax (ivec2)
	vec4 originData; // xy = origin, z = strokeRadius (em; > 0 = centerline stroke), w = unused
};

layout(std430, binding = @osgSlug::atlas.shapes@) readonly buffer AtlasShapeBuffer {
	osgSlug_AtlasShapeData atlasShapes[];
};
)";

const std::string Atlas::SHADER_TYPES = SHADER_ATLAS_TYPES + R"(
// Per-layer data: one entry per layer in each drawable, indexed by (a_position.w - 1).
// Slot order: slughorn contract first (color, gradient), osgSlug machinery last (effectData).
struct osgSlug_LayerData {
	vec4 color; // RGBA flat color
	vec4 gradientMeta; // paint slot with gradientTransform: x = gradientId (1-based) or -patternId, rest per paint type (PaintData, Drawable/Util.hpp)
	vec4 gradientTransform;// gradient transform (B matrix / direction / sweep), or pattern transform + reflect bits
	vec4 effectData; // x = effectId, y = shapeIndex (into AtlasShapeBuffer), z = SDF tile index (into SDFTileBuffer, -1 = no tile), w = effectParam
	vec4 transformData; // xy = layer.transform.xy (canvas-space origin); z = layer.bleed (em); w = pickID (0 = not pickable, see ShapeDrawable::setLayerPickID())
	vec4 axisX; // xyz = model-space direction of +1 em along the quad's X axis, w = worldPerEm rate
	vec4 axisY; // xyz = model-space direction of +1 em along the quad's Y axis, w = worldPerEm rate
};

layout(std430, binding = @osgSlug::layers@) buffer LayerBuffer {
	osgSlug_LayerData layers[];
};
)";

const std::string Atlas::SHADER_VERTEX = R"(
// All per-vertex data the osgSlug_VertexHook receives.
// Use data.pos, data.emCoord, data.origin, data.effectParam, etc.
//
// pos/emCoord are the TRUE authored values - never padded. The AA margin (a ~pixel,
// pixel-denominated) and layer.bleed are pushed outward by main() AFTER the hook runs, at the
// last moment before rasterization, using the em<->world frame the hook returns - so the
// coordinates a hook computes (and the coordinates the user authored) are always exact.
struct osgSlug_VertexHookData {
	vec3 pos; // model-space position (xyz of a_position) - TRUE corner, no padding
	vec2 emCoord; // em-space coordinate - TRUE bounds, no padding
	vec2 uv; // normalized [0,1] UV
	int effectId; // per-layer effect selector (set via setLayerEffectId)
	vec2 origin; // shape origin in em-space (used by Rotate/Scale helpers)
	float effectParam; // per-layer float (set via setLayerEffectParam)
	float time; // osg_SimulationTime
	float bleed; // layer.bleed: em-space CONTENT margin (glow/shadow room), NOT an AA knob
	vec4 axisX; // xyz = model-space direction of +1 em along the quad's X axis, w = worldPerEm
	vec4 axisY; // xyz = model-space direction of +1 em along the quad's Y axis, w = worldPerEm
	// 0-based index of this layer in its drawable (layers[i] in GLSL, sd.layers[i] in Python), for
	// indexing a hook's own per-layer data; -1 for drawables without layers (PathDrawable).
	int layerIndex;
};

// What the osgSlug_VertexHook returns. A rigid hook fills this via osgSlug_VertexDefault()
// and edits pos alone. A hook that changes the local em<->world relationship (non-uniform
// stretch, rotation, scale) must also keep emCoord and the axes truthful: emCoord is what the
// fragment stage samples the curve/band field with, and the axes are what main() uses to push
// the AA margin/bleed outward at a matched rate. Keeping these honest is exactly what makes
// data.fill trustworthy under any deformation - anchored shapes can never drift.
struct osgSlug_VertexHookResult {
	vec3 pos; // TRUE model-space corner position (post-hook)
	vec2 emCoord; // TRUE em coordinate for that corner (post-hook)
	vec4 axisX; // xyz = +1 em X direction (unit), w = worldPerEm rate (post-hook)
	vec4 axisY; // xyz = +1 em Y direction (unit), w = worldPerEm rate (post-hook)
};

// osgSlug_VertexDefault's implementation lives in the main vertex shader only (one definition
// per Program, see SHADER_VERTEX_MAIN) - virtually every vertex hook starts from this, so its
// prototype ships in the base `vertex` pragma rather than behind the optional `vertex_lib` extra
// math helpers below.
osgSlug_VertexHookResult osgSlug_VertexDefault(osgSlug_VertexHookData data);

// Vertex-to-fragment interface contracts. Declared here so hook vertex shaders share the same
// block definition as the main vertex shader without manual duplication.
out osgSlug_GeomBlock {
	vec2 emCoord; // em-space coordinate
	vec2 uv; // normalized [0,1] UV
	vec4 color; // effective layer color
	flat float layerIndex;// 1-based layer index (for osgSlug_layerMask); flat - used as an array index
	vec4 gradientMeta;
	vec4 gradientTransform;
} geom;

out osgSlug_FxBlock {
	flat int effectId;
	flat int gradientId; // > 0 = gradient id, < 0 = -pattern id (the shared paint slot), 0 = flat color
	flat int sdfTile; // index into SDFTileBuffer (fragment only), -1 = no tile
	flat float effectParam;
	flat vec4 bandTransform;
	flat vec4 shapeData;
	flat float strokeRadius; // > 0: the shape's curves are a centerline (slug_RenderStroke())
} fx;
)";

// Opt-in extra math helpers - most hooks never rotate/scale, so these prototypes stay out of
// the base `vertex` pragma. Bodies live in SHADER_VERTEX_MAIN, same as osgSlug_VertexDefault.
const std::string Atlas::SHADER_LIB_VERTEX = R"(
osgSlug_VertexHookResult osgSlug_Vertex_Rotate(osgSlug_VertexHookData data, float angle);
osgSlug_VertexHookResult osgSlug_Vertex_Scale(osgSlug_VertexHookData data, float scale);
)";

const std::string Atlas::SHADER_VERTEX_MAIN = R"(
osgSlug_VertexHookResult osgSlug_VertexDefault(osgSlug_VertexHookData data) {
	osgSlug_VertexHookResult r;
	r.pos = data.pos;
	r.emCoord = data.emCoord;
	r.axisX = data.axisX;
	r.axisY = data.axisY;
	return r;
}

// NOTE: the pivot reconstruction (pos - emCoord + origin) is only correct where one em maps to
// one world unit - a pre-existing, documented limitation (baked curves are the workaround for
// glyphs). It is therefore wrong for PathDrawable's Stamp mode, whose em->world rate is
// u_halfWidth * 2; a Stamp hook that wants to rotate about the instance center should read
// points[gl_InstanceID].xy directly rather than call this helper.
osgSlug_VertexHookResult osgSlug_Vertex_Rotate(osgSlug_VertexHookData data, float angle) {
	float c = cos(angle), s = sin(angle);
	mat2 R = mat2(c, s, -s, c);
	vec2 pivot = data.pos.xy - data.emCoord.xy + data.origin;
	osgSlug_VertexHookResult r = osgSlug_VertexDefault(data);
	r.pos.xy = R * (data.pos.xy - pivot) + pivot;
	r.axisX.xy = R * r.axisX.xy; // rotate the margin-push frame along with the quad
	r.axisY.xy = R * r.axisY.xy;
	return r;
}

osgSlug_VertexHookResult osgSlug_Vertex_Scale(osgSlug_VertexHookData data, float scale) {
	vec2 pivot = data.pos.xy - data.emCoord.xy + data.origin;
	osgSlug_VertexHookResult r = osgSlug_VertexDefault(data);
	r.pos.xy = (data.pos.xy - pivot) * scale + pivot;
	r.axisX.w *= scale; // uniform scale changes the em<->world rate, not the directions
	r.axisY.w *= scale;
	return r;
}
)";

const std::string Atlas::SHADER_FRAGMENT_EMCOORD = R"(
// Vertex-to-fragment interface contracts (matching osgSlug_GeomBlock / osgSlug_FxBlock in vertex).
in osgSlug_GeomBlock {
	vec2 emCoord;
	vec2 uv;
	vec4 color;
	flat float layerIndex;
	vec4 gradientMeta;
	vec4 gradientTransform;
} geom;

in osgSlug_FxBlock {
	flat int effectId;
	flat int gradientId;
	flat int sdfTile;
	flat float effectParam;
	flat vec4 bandTransform;
	flat vec4 shapeData;
	flat float strokeRadius;
} fx;

// Context structs for hook functions
//
// Defined once here so every shader unit that includes this lib sees the same
// definition - no manual sync across compilation units.

// All per-fragment data the osgSlug_MaskHook early hook receives. Called before
// slug_Render - only geom.emCoord and its screen-space derivative exist yet; no fill, no
// sdfDistance, no layerColor. This is deliberate: osgSlug_MaskHook's whole point is to let
// main() discard before paying for slug_Render's curve-band loop on fragments the mask has
// already excluded, so it cannot depend on anything slug_Render produces.
struct osgSlug_MaskHookData {
	vec2 emCoord; // em-space coordinate (geom.emCoord, raw/untiled)
	vec2 uv; // normalized [0,1] UV (geom.uv) - the decal mask hook reads this instead, since a
	// decal quad has no meaningful "canvas em-space"/layer origin of its own to evaluate against.
	vec2 emsPerPixel; // fwidth(geom.emCoord), computed once in main() and shared with every hook
	float time; // osg_SimulationTime
};

// All per-fragment data the osgSlug_FragmentHook receives.
struct osgSlug_FragmentHookData {
	float fill; // Slug analytic coverage [0,1]
	vec2 emCoord; // em-space coordinate
	vec2 uv; // normalized [0,1] UV
	vec4 layerColor; // effective layer color (after gradient resolve)
	int effectId; // per-layer effect selector
	float time; // osg_SimulationTime
	float sdfDistance; // baked SDF/MSDF signed distance: 0.5=edge, >0.5=interior; -1.0=no tile
	float effectParam; // per-layer float (set via setLayerEffectParam)
	// fwidth(geom.emCoord), computed once in main() and shared with every hook. Prefer this over
	// calling fwidth() yourself: a flavor may override it (PathDrawable's Sluggit mode replaces
	// it with an analytic value via osgSlug_FragmentEmCoordHook), and a hook's own fwidth() call
	// would silently bypass that override.
	vec2 emsPerPixel;
	// Centerline strokes only: the em distance from this fragment to the stroke's centerline, and
	// the stroke's radius (it covers strokeDistance <= strokeRadius), so strokeDistance /
	// strokeRadius runs 0 (centerline) to 1 (edge). -1.0 / 0.0 for every other shape. Exact out
	// to about a pixel past the radius; beyond that it may be 1e30 (nothing within reach), which
	// only osgSlug_FragmentExtHook can see, since it also runs for uncovered fragments.
	float strokeDistance;
	float strokeRadius;
	// 0-based index of this layer in its drawable (layers[i] in GLSL, sd.layers[i] in Python), for
	// indexing a hook's own per-layer data; -1 for drawables without layers (PathDrawable).
	int layerIndex;
};

// All per-fragment data the osgSlug_FragmentExtHook pre-discard hook receives.
struct osgSlug_FragmentExtHookData {
	float fill; // Slug analytic coverage [0,1]
	float sdfDistance; // baked SDF/MSDF signed distance: 0.5=edge, >0.5=interior; -1.0=no tile
	float sdfRange; // tile range (em-space half-bandwidth of the distance field); 0.0 = no tile
	vec2 emCoord; // em-space coordinate
	vec2 uv; // normalized [0,1] UV
	vec4 layerColor; // effective layer color (after gradient resolve)
	int effectId; // per-layer effect selector
	float effectParam; // per-layer float (set via setLayerEffectParam)
	float time; // osg_SimulationTime
	vec2 emsPerPixel; // fwidth(emCoord) - em-space per screen pixel
	// Centerline strokes only: the em distance from this fragment to the stroke's centerline, and
	// the stroke's radius (it covers strokeDistance <= strokeRadius), so strokeDistance /
	// strokeRadius runs 0 (centerline) to 1 (edge). -1.0 / 0.0 for every other shape. Exact out
	// to about a pixel past the radius; beyond that it may be 1e30 (nothing within reach), which
	// only osgSlug_FragmentExtHook can see, since it also runs for uncovered fragments.
	float strokeDistance;
	float strokeRadius;
	// 0-based index of this layer in its drawable (layers[i] in GLSL, sd.layers[i] in Python), for
	// indexing a hook's own per-layer data; -1 for drawables without layers (PathDrawable).
	int layerIndex;
};

// Effect texture. Bind any osg::Texture2D to the osgSlug::effect unit in the StateSet.
//
// osgSlug samplers take their unit from a uniform (addSamplerUniforms()), not layout(binding):
// every osgSlug program links these libs into several shader objects, so each sampler is declared
// more than once per program, and NVIDIA's linker rejects identical layout(binding) sampler
// redeclarations whose objects declare other bound samplers in a different order (valid GLSL -
// glslangValidator links it).
uniform sampler2D osgSlug_effectTexture;

// Mask descriptor - populated by osgSlug::RenderMask, bound via RenderGroup/applyMask() at
// draw time (see ShapeDrawable.cpp). Field order matches RenderMask::PackedData exactly
// (largest-alignment-first: minimal std140 padding) - keep the two in sync if either changes.
// type: 0=SDFTile 1=Circle 2=Rect 3=Capsule 4=Arc 5=ArcBand 6=Hexagon 7=Octagon 8=Star
// params: analytical SDF [0..3]; SDFTile: xy = canvas-space position of the tile shape's em origin,
// z = scale about the tile's own center (1 = as baked).
// params2: SDF overflow [4,5]; Arc: angle_end; ArcBand: angle_end + stroke_hw.
// sdfRect/sdfFrame/debug are SDFTile-only fields (sdfRect/sdfFrame mirror osgSlug_SDFTile's);
// sdfRect.zw == 0 means the key has no baked tile. Ignored for analytical types.
// SDFTile sampling reuses osgSlug_sdfTexture (osgSlug::atlas.sdf, always bound by the Atlas's own
// default StateSet) - a mask's tile lives in the same texture every glyph/shape already samples,
// so SHADER_LIB_MASK re-declares that uniform rather than binding a second texture unit to the
// same data (see SHADER_LIB_MASK's LayerBuffer re-declaration for why re-declaring instead of
// importing is the normal, required pattern for a separately-linked shader object).
//
// NOTE: no contentOrigin field here (deliberately removed) - it was a per-MASK value shared
// across every layer in a masked RenderGroup, but "canvas bbox min" is fundamentally a
// per-LAYER property (each layer has its own transform.xy). A single shared value only
// happened to work for single-layer masked composites; multi-layer composites where layers
// sit at different canvas positions (e.g. this file's 2-rect demo, or the paragraph-of-text/
// COLRv1-emoji demos this whole feature targets) need it per-layer. See osgSlug_Mask_Evaluate
// below - it reads transformData.xy from the per-layer LayerBuffer SSBO instead.
struct osgSlug_MaskData {
	vec4 params;
	vec4 sdfRect;
	vec4 sdfFrame;
	vec2 params2;
	int type;
	bool invert;
	bool debug;
};

// osgSlug_MaskHook() below reads this block unconditionally, not just when a mask-aware hook
// opts in, so every Program linking SHADER_FRAG needs a RenderMask bound at this slot (the
// Atlas's null mask by default).
layout(std140, binding = @osgSlug::mask@) uniform osgSlug_MaskBlock {
	osgSlug_MaskData osgSlug_mask;
};

// slug_Shape / slug_Fragment and the slug_ function prototypes (body-free).
#pragma osgSlug slug
)";

// #pragma osgSlug fragment_lib - opt-in extra helper prototypes, matching vertex_lib/mask_lib/
// scanline_lib's convention: genuinely optional, not part of the base hook contract. Bodies for
// all of these live inline in SHADER_FRAG, the one always-linked main fragment unit, unchanged.
const std::string Atlas::SHADER_LIB_FRAGMENT = R"(
vec4 osgSlug_Effect_Checkerboard(float fill, vec2 emCoord, vec4 layerColor);
vec4 osgSlug_Effect_PixelGrid(float fill, vec2 emCoord, vec4 layerColor);
vec4 osgSlug_Effect_TextureFill(float fill, vec2 uv, vec4 layerColor);
vec4 osgSlug_Effect_Wave(float fill, vec2 uv, vec4 layerColor, float time);
vec4 osgSlug_Effect_Glow(float fill, vec2 uv, vec4 layerColor, float time, float circleR);
vec4 osgSlug_Effect_GlowSDF(
	float sdfDistance,
	float sdfRange,
	vec4 layerColor,
	float effectParam,
	out int blendMode
);

// A scalar alpha envelope: 1 before fadeBegin, smoothly falls to 0 by fadeEnd, then remains 0.
// fadeEnd must be greater than fadeBegin.
float osgSlug_Fragment_FadeOut(float time, float fadeBegin, float fadeEnd);

// SDF field helpers (implementations live in SHADER_LIB_SDF, #pragma osgSlug sdf_lib - pulled
// into whichever Program's main fragment unit needs them, SHADER_FRAG or SHADER_PICK_FRAG). Thin
// em-coord wrappers over osgx::sdf's TILE entry (osgx_SDF_TileSample/TileGradient/BevelNormal,
// osgx/SDF.hpp), which does the actual sample/reconstruct/gradient/bevel math. They work on
// whatever the Atlas baked - a single-channel SDF or a multi-channel MSDF - and hand back the
// same scalar either way.
//
// osgSlug_SDF_Sample: signed distance at an ARBITRARY em-space coordinate - same tile mapping as
// the sdfDistance the hooks already receive (0.5=edge, >0.5=interior); returns -1.0 if this shape
// has no baked tile.
//
// osgSlug_SDF_Gradient: em-space gradient of the field (d(sdfDistance)/d(em), points toward the
// interior), by central differences one tile texel wide; vec2(0.0) if no tile. Use THIS - never
// dFdx/dFdy(sdfDistance) - when a hook needs the field's direction: screen-space derivatives are
// constant per 2x2 hardware quad, so anything built from them (a bevel normal, a reflection vector)
// is quantized into pixel-scale blocks that sharp downstream lookups amplify into crunchy edges.
// The tile texture is float, so a texel-baseline difference of it is smooth per pixel.
float osgSlug_SDF_Sample(vec2 emCoord);
vec2 osgSlug_SDF_Gradient(vec2 emCoord);

// osgSlug_SDF_BevelNormal: tilts flatNormal toward the shape's edge as sdfDistance approaches 0.5,
// giving a smoothly-curved "dome"/bevel look across any tile-baked shape (badge, glyph, whatever)
// instead of a flat facet. tangentU/tangentV are the world-space axes the em-space gradient's x/y
// map onto (e.g. camRight/camUp for a camera-facing, un-tilted shape). bevelWidth is in sdfDistance
// units (0.5=edge..1.0=deep interior); bevelStrength scales how far the normal tilts at the rim.
// Returns flatNormal unchanged where there's no tile or no bevel.
vec3 osgSlug_SDF_BevelNormal(
	vec2 emCoord,
	float sdfDistance,
	vec3 flatNormal,
	vec3 tangentU,
	vec3 tangentV,
	float bevelWidth,
	float bevelStrength
);
)";

// #pragma osgSlug slug - the slug_ core's declarations: slug_Shape / slug_Fragment and prototypes
// of the public slug_ functions. Body-free, so any shader object may pull it in (every hook gets
// it through fragment_emcoord); the bodies are slug_lib's.
const std::string Atlas::SHADER_SLUG = R"(
// ------------------------------------------------------------------------------------------------
// slug_Shape / slug_Fragment
//
// The inputs every slug_Render*() call shares, split by lifetime: slug_Shape is where a shape
// lives in the atlas (constant across a layer's quad), slug_Fragment is one sample of it (varies
// per fragment, and per sub-sample in slug_RenderText()). Mirrors slughorn::render's
// Sampler::shape and Sampler::_Fragment (render.hpp).
// ------------------------------------------------------------------------------------------------
struct slug_Shape {
	vec4 bandTransform; // em -> band coordinate: xy = scale, zw = offset
	ivec2 glyphLoc; // band-texture texel of the shape's header
	ivec2 bandMax; // highest band index per axis
};

// emJacobian: the em-space change for a one pixel step along screen x (column 0) and screen y
// (column 1), i.e. mat2(dFdx(em), dFdy(em)); a caller with only per-axis rates passes
// slug_EmJacobian(emsPerPixel).
struct slug_Fragment {
	vec2 renderCoord; // em-space sample point
	mat2 emJacobian;
};

mat2 slug_EmJacobian(vec2 emsPerPixel);
float slug_Render(slug_Shape shape, slug_Fragment frag, out int totalIterations);
float slug_RenderText(slug_Shape shape, slug_Fragment frag, out int totalIterations);
float slug_RenderStroke(
	slug_Shape shape,
	slug_Fragment frag,
	float radius,
	out float distance,
	out int totalIterations
);
float slug_DistanceToCurve(vec2 p1, vec2 p2, vec2 p3);
)";

// #pragma osgSlug slug_lib - the slug_ core: Lengyel's Slug band/curve-texture analytic coverage
// (slug_Render, slug_RenderText), centerline-stroke distance (slug_RenderStroke,
// slug_DistanceToCurve) and their helpers. Pulls in slug. Reads none of osgSlug's interface
// blocks or hooks: a shader needs only the atlas textures (osgSlug::atlas.curve/band slots) and
// osgSlug_texWidth bound, so shaders outside osgSlug's drawables can pull it in too. Contains
// function bodies, so at most one shader object per Program may pull it in (osgSlug's own
// fragment shaders get it through coverage_lib).
const std::string Atlas::SHADER_LIB_SLUG = R"(
#pragma osgSlug slug

uniform sampler2D osgSlug_curveTexture;
uniform usampler2D osgSlug_bandTexture;

// log2(atlas.getTextureWidth()); set by Atlas::createDefaultStateSet() via __builtin_ctz.
uniform int osgSlug_texWidth;

// Must match slughorn::Atlas::INDIRECTION_SIZE.
#define SLUG_INDIRECTION_SIZE 32

uint slug_CalcRootCode(float y1, float y2, float y3) {
	uint i1 = floatBitsToUint(y1) >> 31u;
	uint i2 = floatBitsToUint(y2) >> 30u;
	uint i3 = floatBitsToUint(y3) >> 29u;

	uint shift = (i2 & 2u) | (i1 & ~2u);
	shift = (i3 & 4u) | (shift & ~4u);

	return ((0x2E74u >> shift) & 0x0101u);
}

// Roots t1 = (b - d) / a and t2 = (b + d) / a of a*t^2 - 2*b*t + c. Computed directly, the root
// whose numerator subtracts nearly equal values loses every significant digit once |a| is small
// next to |b| - a nearly straight curve, or a straight edge whose float32 midpoint control point
// leaves a at one ulp of the coordinate magnitude (2^-16 at 128). That root is taken in its equal
// form c / (b + d) or c / (b - d) instead: q = b + sign(b) * d never cancels, so the roots are
// c / q and q / a, continuous across the callers' linear fallback. A clamped (negative)
// discriminant keeps both roots at b / a so a grazing curve's paired contributions still cancel.
// Mirrors slughorn::render::Sampler::_solveRoots().
vec2 slug_SolveRoots(float a, float b, float c) {
	float disc = b * b - a * c;
	float d = sqrt(max(disc, 0.0));
	float q = b >= 0.0 ? b + d : b - d;
	float tFar = q / a;
	float tNear = disc > 0.0 ? c / q : tFar;

	return b >= 0.0 ? vec2(tNear, tFar) : vec2(tFar, tNear);
}

// tangents: the curve's direction at each root, B'(t) / 2 = a * t - b (xy for the first root, zw
// for the second), unnormalized; only the edge ramp reads them (see OSGSLUG_AA_AXIS).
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

// See slug_SolveHorizPoly() for tangents.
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

	bandLoc.y += bandLoc.x >> osgSlug_texWidth;
	bandLoc.x &= (1 << osgSlug_texWidth) - 1;

	return bandLoc;
}

// 2026-08-30: re-derive a curve's second texel location the same way slug_CalcBandLoc()
// re-derives a band fetch's row, instead of flat-adding to curveLoc.x. Packing today always
// aligns a curve's 2 texels to start at an even X so they never straddle a row, making this a
// no-op - but endpoint-shared curve packing (planned) removes that alignment, so a curve's
// second texel CAN legitimately land at the start of the next row.
ivec2 slug_CalcCurveLoc(ivec2 curveLoc, int offset) {
	ivec2 loc = ivec2(curveLoc.x + offset, curveLoc.y);

	loc.y += loc.x >> osgSlug_texWidth;
	loc.x &= (1 << osgSlug_texWidth) - 1;

	return loc;
}

float slug_CalcCoverage(float xcov, float ycov, float xwgt, float ywgt) {
	float coverage = max(
		abs(xcov * xwgt + ycov * ywgt) / max(xwgt + ywgt, 1.0 / 65536.0),
		min(abs(xcov), abs(ycov))
	);

	return clamp(coverage, 0.0, 1.0);
}

// ------------------------------------------------------------------------------------------------
// slug_BandY / slug_BandX
// ------------------------------------------------------------------------------------------------
int slug_BandY(slug_Shape shape, vec2 renderCoord) {
	int q = clamp(
		int(renderCoord.y * shape.bandTransform.y + shape.bandTransform.w),
		0,
		SLUG_INDIRECTION_SIZE - 1
	);

	return int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + q, shape.glyphLoc.y), 0).r);
}

int slug_BandX(slug_Shape shape, vec2 renderCoord) {
	int q = clamp(
		int(renderCoord.x * shape.bandTransform.x + shape.bandTransform.z),
		0,
		SLUG_INDIRECTION_SIZE - 1
	);

	return int(texelFetch(
		osgSlug_bandTexture,
		ivec2(shape.glyphLoc.x + SLUG_INDIRECTION_SIZE + q, shape.glyphLoc.y),
		0
	).r);
}

// ------------------------------------------------------------------------------------------------
// Edge ramp (the default; OSGSLUG_AA_AXIS opts out)
//
// Each crossing's distance is converted to its distance across the edge in screen pixels, divided
// by the edge's ramp width |cos| + |sin| in screen space, so straight edges get a linear ramp
// |cos| + |sin| pixels wide across the edge: the ramp PathDrawable's Sluggit mode draws, softer on
// angled edges and identical on axis-aligned ones. It reads the full em Jacobian, so it holds
// under rotation and perspective. Mirrors slughorn::render::AARamp::Edge (render.hpp), whose
// test/slughorn-test-aa measures it. The weights keep the unscaled axis distance, so a ray nearly
// parallel to an edge stays down-weighted.
//
// OSGSLUG_AA_AXIS restores Lengyel's original: each crossing ramps 1 pixel along its ray's own
// axis (close to an exact box filter) and bands are walked 0.5 pixels deep instead of 2. Measured
// on curve-heavy scenes (Tokyo baked roads), the edge ramp costs 4-8% of GPU time on an RTX 3060
// and up to about 12% on a GTX 1070 inside osgSlug's full fragment shader.
// ------------------------------------------------------------------------------------------------
#pragma import_defines ( OSGSLUG_AA_AXIS )

#ifndef OSGSLUG_AA_AXIS
// Floors the scale so a crossing contributes at most SLUG_AA_REACH pixels behind the sample, which
// the banded walks' early exit relies on; it only bends edges within about 18 degrees of parallel
// to the ray.
const float SLUG_AA_SCALE_FLOOR = 0.25;
const float SLUG_AA_REACH = 0.5 / SLUG_AA_SCALE_FLOOR;

// tangent: em-space curve direction at the crossing; n = (tangent.y, -tangent.x) is its normal.
// The edge's offset along the ray is n.axis * r em, and one screen pixel step changes it by
// n . emJacobian[0] and n . emJacobian[1], so the scale applied to the axis distance in pixels is
// |n.axis| / (pixelsPerEm.axis * (|n . dx| + |n . dy|)). across holds the loop-invariant part:
// n . dx * pixelsPerEm.axis = dot(tangent, across.xy), likewise across.zw for dy (see
// slug_RampAcross()).
float slug_RampScale(vec2 tangent, vec4 across, bool horizontal) {
	float sum = abs(dot(tangent, across.xy)) + abs(dot(tangent, across.zw));

	return sum > 0.0 ? max(SLUG_AA_SCALE_FLOOR, abs(horizontal ? tangent.y : tangent.x) / sum) : 1.0;
}

// The per-ray constants slug_RampScale() reads: n . v = tangent.y * v.x - tangent.x * v.y.
vec4 slug_RampAcross(mat2 emJacobian, float pixelsPerEm) {
	return vec4(-emJacobian[0].y, emJacobian[0].x, -emJacobian[1].y, emJacobian[1].x) * pixelsPerEm;
}
#else
const float SLUG_AA_REACH = 0.5;
#endif

// The em Jacobian of em space axis-aligned with the screen, emsPerPixel em per pixel per axis.
mat2 slug_EmJacobian(vec2 emsPerPixel) {
	return mat2(emsPerPixel.x, 0.0, 0.0, emsPerPixel.y);
}

// ------------------------------------------------------------------------------------------------
// slug_Render
// ------------------------------------------------------------------------------------------------
// Axis mode reads only the per-axis pixels per em frag.emJacobian implies, 1 / (|dx| + |dy|),
// which is 1 / fwidth(em).
float slug_Render(slug_Shape shape, slug_Fragment frag, out int totalIterations) {
	int curveIndex;
	vec2 pixelsPerEm = 1.0 / (abs(frag.emJacobian[0]) + abs(frag.emJacobian[1]));

#ifndef OSGSLUG_AA_AXIS
	vec4 hAcross = slug_RampAcross(frag.emJacobian, pixelsPerEm.x);
#endif

	int bandY = slug_BandY(shape, frag.renderCoord);
	int bandX = slug_BandX(shape, frag.renderCoord);

	float xcov = 0.0;
	float xwgt = 0.0;
	int iters = 0;

	uvec2 hbandData = texelFetch(
		osgSlug_bandTexture,
		ivec2(shape.glyphLoc.x + 2 * SLUG_INDIRECTION_SIZE + bandY, shape.glyphLoc.y),
		0
	).xy;

	for(curveIndex = 0; curveIndex < int(hbandData.x); curveIndex++) {
		iters++;

		// 2026-08-26: re-derive this fetch's row every iteration (instead of computing
		// hbandLoc once and flat-adding curveIndex to its X) so a band's curve-index list
		// can span more than one texture row - see slughorn.cpp's Atlas::build() comment
		// at the (now-removed) "count > _texWidth" guard for the full story.
		ivec2 hbandLoc = slug_CalcBandLoc(shape.glyphLoc, hbandData.y + uint(curveIndex));
		ivec2 curveLoc = ivec2(texelFetch(osgSlug_bandTexture, hbandLoc, 0).xy);

		vec4 p12 = texelFetch(osgSlug_curveTexture, curveLoc, 0) -
			vec4(frag.renderCoord, frag.renderCoord);

		// 2026-08-31: same re-derive-per-fetch pattern as slug_CalcBandLoc above, now applied to
		// a curve's own second texel - needed once packTextures() (slughorn.cpp) started
		// sharing texels between connected curves (Lengyel's Slug convention: a chain of N
		// connected curves costs N+1 texels instead of 2N), which packs densely with no
		// per-curve row alignment. Adds a handful of ALU ops per curve iteration; negligible
		// next to the texture fetch and sqrt-based polynomial solve already in this loop.
		// Shipped as the default (no opt-in flag) - lossless, and verified bit-identical
		// against the pre-sharing renderer at real CJK-atlas scale.
		vec2 p3 = texelFetch(osgSlug_curveTexture, slug_CalcCurveLoc(curveLoc, 1), 0).xy -
			frag.renderCoord;

		if(max(max(p12.x, p12.z), p3.x) * pixelsPerEm.x < -SLUG_AA_REACH) break;

		uint code = slug_CalcRootCode(p12.y, p12.w, p3.y);

		if(code != 0u) {
			vec4 tangents;
			vec2 r = slug_SolveHorizPoly(p12, p3, tangents) * pixelsPerEm.x;
			vec2 rc = r;

#ifndef OSGSLUG_AA_AXIS
			rc *= vec2(
				slug_RampScale(tangents.xy, hAcross, true),
				slug_RampScale(tangents.zw, hAcross, true)
			);
#endif

			if((code & 1u) != 0u) {
				xcov += clamp(rc.x + 0.5, 0.0, 1.0);
				xwgt = max(xwgt, clamp(1.0 - abs(r.x) * 2.0, 0.0, 1.0));
			}

			if(code > 1u) {
				xcov -= clamp(rc.y + 0.5, 0.0, 1.0);
				xwgt = max(xwgt, clamp(1.0 - abs(r.y) * 2.0, 0.0, 1.0));
			}
		}
	}

	float ycov = 0.0;
	float ywgt = 0.0;

#ifndef OSGSLUG_AA_AXIS
	vec4 vAcross = slug_RampAcross(frag.emJacobian, pixelsPerEm.y);
#endif

	uvec2 vbandData = texelFetch(
		osgSlug_bandTexture,
		ivec2(
			shape.glyphLoc.x + 2 * SLUG_INDIRECTION_SIZE + shape.bandMax.y + 1 + bandX,
			shape.glyphLoc.y
		),
		0
	).xy;

	for(curveIndex = 0; curveIndex < int(vbandData.x); curveIndex++) {
		iters++;

		// See the matching comment in the horizontal-band loop above.
		ivec2 vbandLoc = slug_CalcBandLoc(shape.glyphLoc, vbandData.y + uint(curveIndex));
		ivec2 curveLoc = ivec2(texelFetch(osgSlug_bandTexture, vbandLoc, 0).xy);

		vec4 p12 = texelFetch(osgSlug_curveTexture, curveLoc, 0) -
			vec4(frag.renderCoord, frag.renderCoord);

		// See the matching endpoint-sharing tradeoff comment in the horizontal-band loop above.
		vec2 p3 = texelFetch(osgSlug_curveTexture, slug_CalcCurveLoc(curveLoc, 1), 0).xy -
			frag.renderCoord;

		if(max(max(p12.y, p12.w), p3.y) * pixelsPerEm.y < -SLUG_AA_REACH) break;

		uint code = slug_CalcRootCode(p12.x, p12.z, p3.x);

		if(code != 0u) {
			vec4 tangents;
			vec2 r = slug_SolveVertPoly(p12, p3, tangents) * pixelsPerEm.y;
			vec2 rc = r;

#ifndef OSGSLUG_AA_AXIS
			rc *= vec2(
				slug_RampScale(tangents.xy, vAcross, false),
				slug_RampScale(tangents.zw, vAcross, false)
			);
#endif

			if((code & 1u) != 0u) {
				ycov -= clamp(rc.x + 0.5, 0.0, 1.0);
				ywgt = max(ywgt, clamp(1.0 - abs(r.x) * 2.0, 0.0, 1.0));
			}

			if(code > 1u) {
				ycov += clamp(rc.y + 0.5, 0.0, 1.0);
				ywgt = max(ywgt, clamp(1.0 - abs(r.y) * 2.0, 0.0, 1.0));
			}
		}
	}

	totalIterations = iters;

	return slug_CalcCoverage(xcov, ycov, xwgt, ywgt);
}

// ------------------------------------------------------------------------------------------------
// Centerline strokes; mirror slughorn::render::distanceToCurve() and Sampler::_renderStroke()
// (render.hpp).
// ------------------------------------------------------------------------------------------------

// Distance from the origin to B(t) = p1 + 2t * a + t^2 * c.
float slug_DistanceAt(vec2 p1, vec2 a, vec2 c, float t) {
	return length(p1 + t * (2.0 * a + t * c));
}

// Distance from the origin to the quadratic p1, p2, p3 (points already relative to the pixel).
// The nearest point solves B(t) . B'(t) = 0:
//
//     (c . c) t^3 + 3 (a . c) t^2 + (2 (a . a) + p1 . c) t + p1 . a = 0
//
// with a = p2 - p1 and c = p1 - 2 * p2 + p3. Its real roots clamped to [0, 1], plus both
// endpoints (round caps), are the candidates.
float slug_DistanceToCurve(vec2 p1, vec2 p2, vec2 p3) {
	vec2 a = p2 - p1;
	vec2 c = p1 - 2.0 * p2 + p3;
	float cc = dot(c, c);
	float aa = dot(a, a);

	// Degenerate: a segment p1 -> p1 + 2a (or a single point when a is also zero).
	if(cc <= 1e-12 * aa || cc == 0.0) {
		vec2 d = 2.0 * a;
		float len2 = dot(d, d);
		float t = len2 > 0.0 ? clamp(-dot(p1, d) / len2, 0.0, 1.0) : 0.0;

		return length(p1 + t * d);
	}

	// Monic cubic t^3 + ma t^2 + mb t + mk, then depressed with t = u - ma / 3: u^3 + p u + q = 0.
	float ma = 3.0 * dot(a, c) / cc;
	float mb = (2.0 * aa + dot(p1, c)) / cc;
	float mk = dot(p1, a) / cc;
	float p = mb - ma * ma / 3.0;
	float q = 2.0 * ma * ma * ma / 27.0 - ma * mb / 3.0 + mk;
	float shift = -ma / 3.0;
	float disc = q * q / 4.0 + p * p * p / 27.0;
	float best = min(slug_DistanceAt(p1, a, c, 0.0), slug_DistanceAt(p1, a, c, 1.0));

	if(disc > 0.0) {
		// One real root. The cube root takes the sign that adds like signs (no cancellation); the
		// other term is -p / (3 * w).
		float s = sqrt(disc);
		float h = q >= 0.0 ? -q / 2.0 - s : -q / 2.0 + s;
		float w = sign(h) * pow(abs(h), 1.0 / 3.0);
		float u = w != 0.0 ? w - p / (3.0 * w) : 0.0;

		best = min(best, slug_DistanceAt(p1, a, c, clamp(u + shift, 0.0, 1.0)));
	}

	else {
		// Three real roots (p <= 0): the trigonometric form.
		float m = 2.0 * sqrt(max(-p / 3.0, 0.0));
		float arg = m > 0.0 ? clamp(3.0 * q / (p * m), -1.0, 1.0) : 0.0;
		float theta = acos(arg) / 3.0;
		const float third = 2.0943951; // 2 * pi / 3

		for(int i = 0; i < 3; i++) {
			float u = m * cos(theta - float(i) * third);

			best = min(best, slug_DistanceAt(p1, a, c, clamp(u + shift, 0.0, 1.0)));
		}
	}

	return best;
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
float slug_RenderStroke(
	slug_Shape shape,
	slug_Fragment frag,
	float radius,
	out float distance,
	out int totalIterations
) {
	vec2 emsPerPixel = abs(frag.emJacobian[0]) + abs(frag.emJacobian[1]);
	float emPerPixel = max(0.5 * (emsPerPixel.x + emsPerPixel.y), 1e-12);

	int bandY = slug_BandY(shape, frag.renderCoord);
	int bandX = slug_BandX(shape, frag.renderCoord);
	int hHeaders = shape.glyphLoc.x + 2 * SLUG_INDIRECTION_SIZE;
	int vHeaders = hHeaders + shape.bandMax.y + 1;
	uint hcount = texelFetch(osgSlug_bandTexture, ivec2(hHeaders + bandY, shape.glyphLoc.y), 0).x;
	uint vcount = texelFetch(osgSlug_bandTexture, ivec2(vHeaders + bandX, shape.glyphLoc.y), 0).x;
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
	int first = int(texelFetch(osgSlug_bandTexture, ivec2(indir + qFirst, shape.glyphLoc.y), 0).r);
	int last = int(texelFetch(osgSlug_bandTexture, ivec2(indir + qLast, shape.glyphLoc.y), 0).r);

	// Curve points are taken relative to the pixel, so the cutoff is relative too.
	float cutoff = -radius - emPerPixel;
	float d = 1e30;
	int iters = 0;

	for(int band = first; band <= last; band++) {
		uvec2 bandData = texelFetch(
			osgSlug_bandTexture,
			ivec2(headers + band, shape.glyphLoc.y),
			0
		).xy;

		for(int ci = 0; ci < int(bandData.x); ci++) {
			ivec2 bandLoc = slug_CalcBandLoc(shape.glyphLoc, bandData.y + uint(ci));
			ivec2 curveLoc = ivec2(texelFetch(osgSlug_bandTexture, bandLoc, 0).xy);
			vec4 p12 = texelFetch(osgSlug_curveTexture, curveLoc, 0) -
				vec4(frag.renderCoord, frag.renderCoord);
			vec2 p3 = texelFetch(osgSlug_curveTexture, slug_CalcCurveLoc(curveLoc, 1), 0).xy -
				frag.renderCoord;
			float maxCoord = horizontal ? max(max(p12.x, p12.z), p3.x) : max(max(p12.y, p12.w), p3.y);

			if(maxCoord < cutoff) break;

			iters++;

			d = min(d, slug_DistanceToCurve(p12.xy, p12.zw, p3));
		}
	}

	totalIterations = iters;
	distance = d;

	return clamp((radius - d) / emPerPixel + 0.5, 0.0, 1.0);
}

// ------------------------------------------------------------------------------------------------
// slug_RenderText
//
// Below 16 ppem, blends toward the mean of 4 extra slug_Render() samples (fully by 8 ppem);
// OSGSLUG_NO_MSAA turns that off. The samples are a 2x2 grid of half-pixel boxes that tile the
// pixel: each sits a quarter pixel from the center along both screen axes and filters over half
// the pixel's em Jacobian, so their mean is still a one-pixel box. The offsets go through the
// Jacobian, so they stay inside the pixel's footprint under rotation and perspective.
// ------------------------------------------------------------------------------------------------
#pragma import_defines ( OSGSLUG_NO_MSAA )

float slug_RenderText(slug_Shape shape, slug_Fragment frag, out int totalIterations) {
	vec2 emsPerPixel = abs(frag.emJacobian[0]) + abs(frag.emJacobian[1]);
	float ppem = 1.0 / max(emsPerPixel.x, emsPerPixel.y);

	int iters;
	float c = slug_Render(shape, frag, iters);

#ifndef OSGSLUG_NO_MSAA
	if(ppem < 16.0) {
		mat2 sub = frag.emJacobian * 0.5;
		vec2 dx = frag.emJacobian[0] * 0.25;
		vec2 dy = frag.emJacobian[1] * 0.25;
		int i1, i2, i3, i4;
		float msaa = 0.25 * (
			slug_Render(shape, slug_Fragment(frag.renderCoord - dx - dy, sub), i1) +
			slug_Render(shape, slug_Fragment(frag.renderCoord + dx - dy, sub), i2) +
			slug_Render(shape, slug_Fragment(frag.renderCoord - dx + dy, sub), i3) +
			slug_Render(shape, slug_Fragment(frag.renderCoord + dx + dy, sub), i4)
		);
		float msaaAmount = 1.0 - smoothstep(8.0, 16.0, ppem);

		c = mix(c, msaa, msaaAmount);

		iters += i1 + i2 + i3 + i4;
	}
#endif

	totalIterations = iters;

	return c;
}

// Unit-square coverage, gated by OSGSLUG_UNIT_SQUARE (set by PathDrawable's Sluggit mode when no
// shape key is set). slug_Render()'s own loop evaluated in closed form for the square (0,0)-(1,1):
// its four edges are straight, so each ray's crossings are known without any band or curve
// fetches. The horizontal ray crosses x=0 and x=1 only while 0 <= y <= 1, the vertical ray crosses
// y=0 and y=1 only while 0 <= x <= 1, and each crossing contributes exactly what slug_Render()'s
// loop would (coverage clamp(r + 0.5), weight clamp(1 - 2|r|)). Both rays are taken with the
// square's interior positive; slug_CalcCoverage() only needs their signs to agree.
#pragma import_defines ( OSGSLUG_UNIT_SQUARE )

#ifdef OSGSLUG_UNIT_SQUARE
float slug_RenderUnitSquare(vec2 renderCoord, vec2 pixelsPerEm, out int totalIterations) {
	vec2 r0 = -renderCoord * pixelsPerEm;
	vec2 r1 = (1.0 - renderCoord) * pixelsPerEm;
	vec2 cov = clamp(r1 + 0.5, 0.0, 1.0) - clamp(r0 + 0.5, 0.0, 1.0);
	vec2 wgt = max(clamp(1.0 - abs(r0) * 2.0, 0.0, 1.0), clamp(1.0 - abs(r1) * 2.0, 0.0, 1.0));

	// cov.x/wgt.x are the horizontal ray's, which exists only inside the square's Y span; likewise
	// cov.y/wgt.y and the X span.
	float hasX = step(0.0, renderCoord.y) * step(renderCoord.y, 1.0);
	float hasY = step(0.0, renderCoord.x) * step(renderCoord.x, 1.0);

	totalIterations = 0;

	return slug_CalcCoverage(cov.x * hasX, cov.y * hasY, wgt.x * hasX, wgt.y * hasY);
}
#endif
)";

// osgSlug_CoverageFill(), which wraps the slug_ core (slug_lib, pulled in here) with the exact
// early-mask-discard-then-fill sequence main() (SHADER_FRAG) itself uses, plus fill patterns
// (osgSlug_PatternFill). Always linked into SHADER_FRAG via #pragma osgSlug coverage_lib (see its
// own pull-in comment there) - factored out into its own catalog entry, not just left inline, so
// osgSlug's pick fragment shader can pull in the SAME functions and get byte-identical coverage
// decisions instead of re-deriving Slug's own math a second time.
// Prerequisites (the consuming shader must already have, BEFORE this pragma): #pragma osgSlug
// fragment_emcoord (geom/fx blocks + osgSlug_MaskHookData), `uniform float
// osg_SimulationTime;`, `uniform bool osgSlug_textMode;`.
const std::string Atlas::SHADER_LIB_COVERAGE = R"(

// Forward declarations only (safe to repeat across shader objects linked into one Program,
// unlike function bodies) - this lib's own osgSlug_CoverageFill() below needs them regardless of
// whether the consuming shader happens to also declare/use them itself (SHADER_FRAG does, later,
// for its own osgSlug_FragmentHook/FragmentExtHook calls; osgSlug's pick fragment shader doesn't
// need either directly, only through here).
float osgSlug_MaskHook(osgSlug_MaskHookData data);
vec2 osgSlug_FragmentEmCoordHook(vec2 emCoord, inout vec2 emsPerPixel, int effectId, float time);

#pragma osgSlug slug_lib

// Fill patterns (slughorn::PatternInfo), gated by OSGSLUG_WITH_PATTERNS (set by
// Atlas::createDefaultStateSet() only when the Atlas has patterns, same as OSGSLUG_WITH_SDF).
//
// A pattern layer's paint slot (see PaintData in Drawable/Util.hpp) carries -patternId in
// fx.gradientId, PatternInfo::transform in geom.gradientMeta.yzw = (xx, yx, xy) and
// geom.gradientTransform.xyz = (yy, dx, dy), and reflect bits in geom.gradientTransform.w
// (1 = X, 2 = Y). The atlas-level half - the cell and a copy of the tile shape's band data - is
// the osgSlug::atlas.patterns entry. Redeclared here because fragment shader objects never get
// SHADER_TYPES (see SHADER_PICK_FRAG's LayerBuffer comment).
#pragma import_defines ( OSGSLUG_WITH_PATTERNS )

#ifdef OSGSLUG_WITH_PATTERNS
struct osgSlug_AtlasPatternData {
	vec4 cell; // xy = cell origin, zw = cell size, in the tile shape's em-space
	vec4 bandTransform; // the tile shape's, as in osgSlug_AtlasShapeData
	vec4 shapeData; // the tile shape's, as in osgSlug_AtlasShapeData
};

layout(std430, binding = @osgSlug::atlas.patterns@) readonly buffer AtlasPatternBuffer {
	osgSlug_AtlasPatternData atlasPatterns[];
};

// Coverage [0,1] of pattern `index`'s tile at region em-coordinate `em`. emsPerPixel is the
// region's; the tile's is derived from the transform's linear part rather than fwidth(), which
// would blow up where the cell remap jumps at every cell seam.
float osgSlug_PatternFill(int index, vec2 em, vec2 emsPerPixel, out int iterations) {
	osgSlug_AtlasPatternData pd = atlasPatterns[index];

	vec2 col0 = geom.gradientMeta.yz; // (xx, yx)
	vec2 col1 = vec2(geom.gradientMeta.w, geom.gradientTransform.x); // (xy, yy)
	vec2 p = col0 * em.x + col1 * em.y + geom.gradientTransform.yz;

	vec2 size = pd.cell.zw;
	vec2 q = p - pd.cell.xy;
	vec2 k = floor(q / size);

	q -= k * size;

	int reflectBits = int(geom.gradientTransform.w + 0.5);

	if((reflectBits & 1) != 0 && mod(k.x, 2.0) != 0.0) q.x = size.x - q.x;
	if((reflectBits & 2) != 0 && mod(k.y, 2.0) != 0.0) q.y = size.y - q.y;

	vec2 tileEmsPerPixel = abs(col0) * emsPerPixel.x + abs(col1) * emsPerPixel.y;

	return slug_Render(
		slug_Shape(pd.bandTransform, ivec2(pd.shapeData.xy), ivec2(pd.shapeData.zw)),
		slug_Fragment(pd.cell.xy + q, slug_EmJacobian(tileEmsPerPixel)),
		iterations
	);
}
#endif

// Computes Slug's own analytic fill coverage [0,1] for the CURRENT fragment, exactly like
// main()'s own (former) inline computation - INCLUDING the same early mask discard (see
// osgSlug_MaskHook's own doc comment in SHADER_FRAGMENT_EMCOORD): a masked-away fragment
// never returns from this call at all, same as before.
//
// Deliberately excludes osgSlug_FragmentExtHook (glow/halo effects can make a fragment visible even
// where Slug's own fill is exactly 0) and the text-mode stem-darkening/gamma reshaping main()
// applies afterward (an AA-only cosmetic adjustment on values already inside (0,1); immaterial to a
// covered/not-covered decision).
//
// out maskFill: the same mask-coverage value main() folds into its final alpha later - callers
// that don't need it (a pick fragment shader) can still just declare a throwaway local for it.
// out strokeDistance: slug_RenderStroke()'s distance for a centerline stroke, -1.0 otherwise.
// out iterations: slug_Render's own iteration count, needed only for main()'s heatmap debug
// modes - a pick fragment shader can likewise ignore it via a throwaway local.
float osgSlug_CoverageFill(out float maskFill, out float strokeDistance, out int iterations) {
	strokeDistance = -1.0;

	vec2 emsPerPixel = fwidth(geom.emCoord);
	vec2 emDx = dFdx(geom.emCoord);
	vec2 emDy = dFdy(geom.emCoord);

	// Patterns read geom.emCoord, like gradients - the coordinate the drawable authored, not
	// osgSlug_FragmentEmCoordHook's - so the rate is kept before the hook can rewrite it.
	vec2 paintEmsPerPixel = emsPerPixel;

	maskFill = osgSlug_MaskHook(
		osgSlug_MaskHookData(geom.emCoord, geom.uv, emsPerPixel, osg_SimulationTime)
	);

	if(maskFill < 0.001) discard;

	vec2 renderCoord = osgSlug_FragmentEmCoordHook(
		geom.emCoord,
		emsPerPixel,
		fx.effectId,
		osg_SimulationTime
	);
	vec2 pixelsPerEm = 1.0 / emsPerPixel;

	// The hook may rewrite emsPerPixel (Sluggit, tiling); each em axis of the Jacobian is rescaled
	// to match it, which keeps a per-axis scale exact and leaves an unchanged rate untouched.
	vec2 emScale = emsPerPixel / max(abs(emDx) + abs(emDy), vec2(1e-30));
	mat2 emJacobian = mat2(emDx * emScale, emDy * emScale);

#ifdef OSGSLUG_UNIT_SQUARE
	float fill = slug_RenderUnitSquare(renderCoord, pixelsPerEm, iterations);
#else
	slug_Shape shape = slug_Shape(fx.bandTransform, ivec2(fx.shapeData.xy), ivec2(fx.shapeData.zw));
	slug_Fragment frag = slug_Fragment(renderCoord, emJacobian);

	// The shape's kind picks the method: a stroke radius means its curves are a centerline.
	float fill = fx.strokeRadius > 0.0
		? slug_RenderStroke(shape, frag, fx.strokeRadius, strokeDistance, iterations)
		: osgSlug_textMode
			? slug_RenderText(shape, frag, iterations)
			: slug_Render(shape, frag, iterations)
	;
#endif

#ifdef OSGSLUG_WITH_PATTERNS
	// A pattern layer's coverage is its region's times its tile's - so picking (which shares this
	// function) also sees the gaps between tiles.
	if(fx.gradientId < 0 && fill > 0.0) {
		int tileIterations;

		fill *= osgSlug_PatternFill(-fx.gradientId - 1, geom.emCoord, paintEmsPerPixel, tileIterations);

		iterations += tileIterations;
	}
#endif

	return fill;
}
)";

// #pragma osgSlug fragment - SHADER_FRAGMENT_EMCOORD plus a default (identity passthrough)
// osgSlug_FragmentEmCoordHook body, merged into one pragma - see Atlas.hpp's declaration comment
// for the safety invariant (exactly one shader object per Program may ever pull this).
const std::string Atlas::SHADER_FRAGMENT = SHADER_FRAGMENT_EMCOORD + R"(
vec2 osgSlug_FragmentEmCoordHook(vec2 emCoord, inout vec2 emsPerPixel, int effectId, float time) {
	return emCoord;
}
)";

const std::string Atlas::SHADER_VERT = R"(
#version 430 core

#pragma osgSlug vertex,vertex_lib,vertex_main

// AA margin in PIXELS, pushed outward at the last moment before rasterization (see main()).
// Deliberately an internal constant, not an authoring value: the margin exists only so the
// rasterizer has fragments to shade slightly past the true edge - it is an implementation
// detail of rasterization, never part of the user's coordinates.
const float OSGSLUG_MARGIN_PX = 1.5;

layout(location = 0) in vec4 a_position; // xyz = world pos (TRUE corner), w = layer index (1-based)
layout(location = 1) in vec4 a_emCoord; // xy = em-coord (TRUE bounds), zw = UV [0,1]

#ifdef OSGSLUG_AXIS_PER_VERTEX
// Real per-vertex tangent frame (SubdividedDrawable, curved custom posFn only) - see
// Atlas::createSubdividedProgram() and SubdividedDrawable::compile(). Same meaning as
// osgSlug_LayerData's axisX/axisY, just supplied per-vertex instead of per-layer, since a
// curved surface's true em<->world rate/direction varies continuously over (u,v) - a single
// per-layer constant is only exact for a flat, uniformly-scaled quad.
layout(location = 2) in vec4 a_axisX; // xyz = model-space dir of +1 em along X, w = worldPerEm rate
layout(location = 3) in vec4 a_axisY; // xyz = model-space dir of +1 em along Y, w = worldPerEm rate
#endif

uniform mat4 osg_ModelViewProjectionMatrix;
uniform float osg_SimulationTime;
uniform vec2 osgSlug_viewport; // live viewport size (Atlas::ViewportUniformCallback)

// Defined in the linked effects or noop unit.
osgSlug_VertexHookResult osgSlug_VertexHook(osgSlug_VertexHookData data);

// +/-1 at quad-boundary corners (uv is exactly 0 or 1 there), 0 for interior grid vertices
// (SubdividedDrawable) so they are never pushed.
vec2 osgSlug_CornerDir(vec2 uv) {
	return vec2(
		uv.x <= 0.0 ? -1.0 : (uv.x >= 1.0 ? 1.0 : 0.0),
		uv.y <= 0.0 ? -1.0 : (uv.y >= 1.0 ? 1.0 : 0.0)
	);
}

// World units per screen pixel at pos, moving along the (unit) model-space direction axis.
// Exact under an orthographic projection; first-order (excellent) under perspective.
float osgSlug_WorldPerPixel(vec3 pos, vec3 axis) {
	vec4 c = osg_ModelViewProjectionMatrix * vec4(pos, 1.0);
	vec4 d = osg_ModelViewProjectionMatrix * vec4(axis, 0.0);
	float cw2 = max(c.w * c.w, 1e-12);
	vec2 ndcPerWorld = (d.xy * c.w - c.xy * d.w) / cw2;
	float pixelsPerWorld = length(ndcPerWorld * osgSlug_viewport * 0.5);
	return 1.0 / max(pixelsPerWorld, 1e-8);
}

void main() {
	int layerIdx = int(a_position.w + 0.5) - 1;
	osgSlug_LayerData ld = layers[layerIdx];
	osgSlug_AtlasShapeData sd = atlasShapes[int(ld.effectData.y + 0.5)];

	int effectId = int(ld.effectData.x + 0.5);

	osgSlug_VertexHookData vData;

	vData.pos = a_position.xyz;
	vData.emCoord = a_emCoord.xy;
	vData.uv = a_emCoord.zw;
	vData.effectId = effectId;
	vData.origin = sd.originData.xy;
	vData.effectParam = ld.effectData.w;
	vData.time = osg_SimulationTime;
	vData.bleed = ld.transformData.z;
	vData.layerIndex = layerIdx;

#ifdef OSGSLUG_AXIS_PER_VERTEX
	vData.axisX = a_axisX;
	vData.axisY = a_axisY;

#else
	vData.axisX = ld.axisX;
	vData.axisY = ld.axisY;
#endif

	osgSlug_VertexHookResult r = osgSlug_VertexHook(vData);

	// Rasterization-space fudge, applied at the LAST possible moment: push boundary corners
	// outward by the pixel AA margin plus any authored layer.bleed, and push emCoord by the
	// exactly-matching em amount, so the em<->world rate across the margin band equals the
	// quad's own (post-hook) rate BY CONSTRUCTION. The authored/logical coordinates in r are
	// never disturbed - anchored shapes cannot drift, by design rather than by tuning.
	vec2 dir = osgSlug_CornerDir(a_emCoord.zw);
	float rateX = max(r.axisX.w, 1e-8);
	float rateY = max(r.axisY.w, 1e-8);
	float pushX = dir.x * (OSGSLUG_MARGIN_PX * osgSlug_WorldPerPixel(r.pos, r.axisX.xyz) + vData.bleed * rateX);
	float pushY = dir.y * (OSGSLUG_MARGIN_PX * osgSlug_WorldPerPixel(r.pos, r.axisY.xyz) + vData.bleed * rateY);
	vec3 pos = r.pos + r.axisX.xyz * pushX + r.axisY.xyz * pushY;

	geom.emCoord = r.emCoord + vec2(pushX / rateX, pushY / rateY);
	geom.uv = a_emCoord.zw;
	geom.layerIndex = a_position.w;
	geom.color = ld.color;
	geom.gradientMeta = ld.gradientMeta;
	geom.gradientTransform = ld.gradientTransform;

	fx.bandTransform = sd.bandTransform;
	fx.shapeData = sd.shapeData;
	fx.strokeRadius = sd.originData.z;
	fx.effectId = effectId;
	fx.sdfTile = ld.effectData.z < 0.0 ? -1 : int(ld.effectData.z + 0.5);
	fx.effectParam = ld.effectData.w;
	fx.gradientId = int(floor(ld.gradientMeta.x + 0.5)); // floor, not int(): pattern ids are negative

	gl_Position = osg_ModelViewProjectionMatrix * vec4(pos, 1.0);
}
)";

// TODO: SO MUCH of this is the exact same as `SHADER_VERT` above! Make a common helper?
const std::string Atlas::SHADER_VERT_DECAL = R"(
#version 430 core

#pragma osgSlug vertex,vertex_lib,vertex_main

// Vertex layout (set by DecalDrawable::compile()):
//
// a_position: xy = (lu, lv) normalized grid in [0,1], z = 0, w = layer index (1-based)
// a_emCoord: xy = shape em-space coordinate, zw = (lu, lv) UV

layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_emCoord;

uniform mat4 osg_ModelViewProjectionMatrix;
uniform float osg_SimulationTime;

// Defined in the linked effects or noop unit.
osgSlug_VertexHookResult osgSlug_VertexHook(osgSlug_VertexHookData data);

struct osgSlug_DecalLayerData {
	vec4 color;
	vec4 gradientMeta;
	vec4 gradientTransform;
	vec4 effectData;
	vec4 center;
	vec4 tangentEast;
	vec4 tangentNorth;
};

layout(std430, binding = @osgSlug::layers@) buffer DecalLayerBuffer {
	osgSlug_DecalLayerData decalLayers[];
};

void main() {
	int layerIdx = int(a_position.w + 0.5) - 1;
	osgSlug_DecalLayerData ld = decalLayers[layerIdx];
	osgSlug_AtlasShapeData sd = atlasShapes[int(ld.effectData.y + 0.5)];

	int effectId = int(ld.effectData.x + 0.5);

	// Map normalized grid [0,1] to centered [-0.5, 0.5], then displace along tangent frame.
	float lu = a_position.x - 0.5;
	float lv = a_position.y - 0.5;

	vec3 P = ld.center.xyz;
	float sphereR = ld.center.w;
	vec3 Te = ld.tangentEast.xyz;
	vec3 Tn = ld.tangentNorth.xyz;

	vec3 planePos = P + lu * Te + lv * Tn;

	// sphereR == 0 is the planar sentinel (DecalDrawable::addPlanarDecal()): use the tangent-plane
	// point directly, no gnomonic reprojection. sphereR > 0 keeps the original sphere-surface
	// projection back onto the sphere.
	vec3 world = sphereR > 0.0 ? normalize(planePos) * sphereR : planePos;

	osgSlug_VertexHookData vData;

	vData.pos = world;
	vData.emCoord = a_emCoord.xy;
	vData.uv = a_emCoord.zw;
	vData.effectId = effectId;
	vData.origin = sd.originData.xy;
	vData.effectParam = ld.effectData.w;
	vData.time = osg_SimulationTime;
	vData.layerIndex = layerIdx;
	// TODO(expand-removal): decals still bake their AA margin on the CPU (DecalDrawable.cpp's
	// DECAL_EXPAND) rather than using the GPU-live margin push, so hooks get a neutral frame
	// here and main() applies no push. Adapt like SHADER_VERT when decals get the full
	// treatment (the tangent frame Te/Tn is the natural axis source).
	vData.bleed = 0.0;
	vData.axisX = vec4(1.0, 0.0, 0.0, 1.0);
	vData.axisY = vec4(0.0, 1.0, 0.0, 1.0);

	osgSlug_VertexHookResult r = osgSlug_VertexHook(vData);
	vec3 pos = r.pos;

	geom.emCoord = r.emCoord;
	geom.uv = a_emCoord.zw;
	geom.layerIndex = a_position.w;
	geom.color = ld.color;
	geom.gradientMeta = ld.gradientMeta;
	geom.gradientTransform = ld.gradientTransform;

	fx.bandTransform = sd.bandTransform;
	fx.shapeData = sd.shapeData;
	fx.strokeRadius = sd.originData.z;
	fx.effectId = effectId;
	fx.gradientId = int(floor(ld.gradientMeta.x + 0.5)); // floor, not int(): pattern ids are negative
	fx.sdfTile = ld.effectData.z < 0.0 ? -1 : int(ld.effectData.z + 0.5);
	fx.effectParam = ld.effectData.w;

	gl_Position = osg_ModelViewProjectionMatrix * vec4(pos, 1.0);
}
)";

// osgSlug_SDF_Sample/Gradient/BevelNormal/TileRange: osgSlug's own "em coord" API over a baked
// tile, delegating the actual sample/reconstruct/gradient/bevel math to osgx::sdf's TILE entry
// (see osgx/SDF.hpp's catalog comment and its own extraction-history note - osgx_SDF_TileTexel/
// TileSample/TileGradient/BevelNormal used to live here as osgSlug_SDF_TileTexel/TileSample,
// extracted 2026-10-12 since they were already pure math with zero osgSlug state beyond an
// explicit texture/rect/frame/coord). What stays HERE, and is genuinely osgSlug-specific: the
// "many tiles in one shared atlas, indexed per-fragment" scheme (osgSlug_sdfTexture/sdfType +
// the sdfTiles SSBO + fx.sdfTile), and the "em coord" framing itself - osgx's TILE functions have
// no opinion on what `coord` means. Pulled into SHADER_FRAG and SHADER_PICK_FRAG alike via
// #pragma osgSlug sdf_lib, so the two Programs can never compute a different answer for the same
// tile. Prerequisite (the consuming shader must already have, BEFORE this pragma): #pragma
// osgSlug fragment_emcoord (for fx.sdfTile, read by Sample/Gradient/TileRange).
//
// OSGSLUG_WITH_SDF (Atlas::createDefaultStateSet(), set only when _sdfTexture.valid()): an Atlas
// that never baked a single SDF/MSDF tile shouldn't compile the tile-sampling uniforms/SSBO/osgx
// pull at all, not just leave them declared-but-unbound - see the #else branch below, which keeps
// every entry point present (so SHADER_FRAG's main() and any fragment_lib-consuming hook still
// link) but makes each one a trivial "no tile" no-op instead.
const std::string Atlas::SHADER_LIB_SDF = R"(
#pragma import_defines ( OSGSLUG_WITH_SDF )

#ifdef OSGSLUG_WITH_SDF

uniform sampler2D osgSlug_sdfTexture;
uniform int osgSlug_sdfType; // 0 = SDF (read .r), 1 = MSDF (median of .rgb)

// The SDF-only tile table (osgSlug::atlas.sdfTiles), one entry per baked tile; a layer's effectData.z holds its
// index, which reaches here as fx.sdfTile. Deliberately its own buffer - the shape record
// (osgSlug_AtlasShapeData) and layer record stay SDF-free. rect = (x, y, w, h) in texels; frame =
// (emOrigin.x, emOrigin.y, texelsPerEm, range): texel = rect.xy + (em - frame.xy) * frame.z (see
// osgx_SDF_TileTexel, osgx/SDF.hpp, for the shared math this feeds).
struct osgSlug_SDFTile {
	vec4 rect;
	vec4 frame;
};

layout(std430, binding = @osgSlug::atlas.sdfTiles@) readonly buffer SDFTileBuffer {
	osgSlug_SDFTile sdfTiles[];
};

// osgx_SDF_TileTexel/TileSample/TileGradient/BevelNormal (osgx/SDF.hpp), plus their SAMPLING
// dependency (osgx_SDF_Median). DEFINED here - the one place SHADER_LIB_SDF is pulled into any
// given Program - and only DECLARED (SAMPLING_DECL,TILE_DECL) by SHADER_LIB_MASK, since GLSL
// rejects one function defined twice across a Program's shader objects. SAMPLING must precede
// TILE (osgx_SDF_TileSample calls osgx_SDF_Median) - see osgx/SDF.hpp's own TILE comment.
#pragma osgx::sdf SAMPLING,TILE

// osgSlug_SDF_Sample: signed distance at an ARBITRARY em-space coordinate - same tile mapping as
// the sdfDistance the hooks already receive (0.5=edge, >0.5=interior); returns -1.0 if this shape
// has no baked tile.
float osgSlug_SDF_Sample(vec2 emCoord) {
	if(fx.sdfTile < 0) return -1.0;

	osgSlug_SDFTile tile = sdfTiles[fx.sdfTile];

	return osgx_SDF_TileSample(osgSlug_sdfTexture, tile.rect, tile.frame, emCoord, osgSlug_sdfType);
}

// osgSlug_SDF_Gradient: em-space gradient of the field (d(sdfDistance)/d(em), points toward the
// interior); vec2(0.0) if no tile. See osgx_SDF_TileGradient's own comment for why central
// differences, not dFdx/dFdy(sdfDistance).
vec2 osgSlug_SDF_Gradient(vec2 emCoord) {
	if(fx.sdfTile < 0) return vec2(0.0);

	osgSlug_SDFTile tile = sdfTiles[fx.sdfTile];

	return osgx_SDF_TileGradient(osgSlug_sdfTexture, tile.rect, tile.frame, emCoord, osgSlug_sdfType);
}

// osgSlug_SDF_BevelNormal: tilts flatNormal toward the shape's edge as sdfDistance approaches 0.5,
// giving a smoothly-curved "dome"/bevel look across any tile-baked shape (badge, glyph, whatever)
// instead of a flat facet. tangentU/tangentV are the world-space axes the em-space gradient's x/y
// map onto (e.g. camRight/camUp for a camera-facing, un-tilted shape). bevelWidth is in sdfDistance
// units (0.5=edge..1.0=deep interior); bevelStrength scales how far the normal tilts at the rim.
// Returns flatNormal unchanged where there's no tile or no bevel. Thin em-coord wrapper over
// osgx_SDF_BevelNormal, which takes an already-resolved gradient instead of a coord.
vec3 osgSlug_SDF_BevelNormal(
	vec2 emCoord,
	float sdfDistance,
	vec3 flatNormal,
	vec3 tangentU,
	vec3 tangentV,
	float bevelWidth,
	float bevelStrength
) {
	return osgx_SDF_BevelNormal(
		osgSlug_SDF_Gradient(emCoord),
		sdfDistance,
		flatNormal,
		tangentU,
		tangentV,
		bevelWidth,
		bevelStrength
	);
}

// The tile's distance range (frame.w, em-space half-bandwidth), or 0.0 for no tile - feeds
// osgSlug_FragmentExtHookData.sdfRange (SHADER_FRAG's main()). Kept here, as a function, instead of
// main() indexing sdfTiles[] inline, so main() calls one name either way and needs no #ifdef
// of its own - the #else branch below is the actual gate.
float osgSlug_SDF_TileRange(int sdfTile) {
	return sdfTile >= 0 ? sdfTiles[sdfTile].frame.w : 0.0;
}

#else // !OSGSLUG_WITH_SDF: this Atlas never baked a tile - every entry point is a harmless no-op.

float osgSlug_SDF_Sample(vec2 emCoord) { return -1.0; }
vec2 osgSlug_SDF_Gradient(vec2 emCoord) { return vec2(0.0); }

vec3 osgSlug_SDF_BevelNormal(
	vec2 emCoord,
	float sdfDistance,
	vec3 flatNormal,
	vec3 tangentU,
	vec3 tangentV,
	float bevelWidth,
	float bevelStrength
) {
	return flatNormal;
}

float osgSlug_SDF_TileRange(int sdfTile) { return 0.0; }

#endif
)";

// Main fragment shader. Unexpanded; createProgram() expands its pragmas. Pulls in
// `fragment_emcoord` (struct defs), interface-only, never the body-bearing `fragment` - this is one of the always-linked units that must never
// collide with whichever FragmentHook is active (see Atlas.hpp's SHADER_FRAGMENT_EMCOORD
// comment). The effect-helper bodies below don't need `fragment_lib` pulled in for themselves -
// they're defined, not called, here; hook units pull fragment_lib to get their prototypes.
const std::string Atlas::SHADER_FRAG = R"(
#version 430 core

#pragma osgSlug fragment_emcoord

vec4 osgSlug_Effect_Checkerboard(float fill, vec2 emCoord, vec4 layerColor) {
	const float SCALE = 300.0;
	vec2 s = emCoord * SCALE;
	float check = mod(floor(s.x) + floor(s.y), 2.0);
	vec3 colorA = layerColor.rgb;
	vec3 colorB = min(layerColor.rgb + vec3(0.25), vec3(1.0));
	return vec4(mix(colorA, colorB, check), fill * layerColor.a);
}

vec4 osgSlug_Effect_PixelGrid(float fill, vec2 emCoord, vec4 layerColor) {
	const float SCALE = 200.0;
	vec2 s = emCoord * SCALE;
	vec2 f = fract(s);
	vec2 edgeDist = min(f, 1.0 - f);
	vec2 fw = fwidth(s);
	vec2 lineMask = smoothstep(fw, vec2(0.0), edgeDist);
	float atLine = max(lineMask.x, lineMask.y);
	vec3 cellColor = min(layerColor.rgb + vec3(0.12), vec3(1.0));
	vec3 lineColor = layerColor.rgb * 0.55;
	return vec4(mix(cellColor, lineColor, atLine), fill * layerColor.a);
}

vec4 osgSlug_Effect_TextureFill(float fill, vec2 uv, vec4 layerColor) {
	vec4 s = texture(osgSlug_effectTexture, uv);
	return vec4(mix(layerColor.rgb, s.rgb, s.a), fill * layerColor.a);
}

vec4 osgSlug_Effect_Wave(float fill, vec2 uv, vec4 layerColor, float time) {
	float scrolled = uv.x + time * 0.3;
	float wave = sin(scrolled * 6.28318 * 3.0) * 0.15 + 0.5;
	float dist = abs(uv.y - wave);
	float edge = smoothstep(0.04, 0.01, dist);
	vec3 colorTop = vec3(1.0, 0.6, 0.1);
	vec3 colorBottom = vec3(0.1, 0.5, 1.0);
	vec3 waveFill = uv.y > wave ? colorTop : colorBottom;
	return vec4(mix(waveFill, vec3(1.0), edge), fill * layerColor.a);
}

vec4 osgSlug_Effect_Glow(float fill, vec2 uv, vec4 layerColor, float time, float circleR) {
	vec2 p = uv * 2.0 - 1.0;
	float dist = abs(length(p) - circleR);

	vec2 lightDir = normalize(vec2(sin(time), cos(time)));
	float spotlight = dot(p, lightDir) + 1.0;

	float glow = 0.09 / (dist + 0.008);

	const float GLOW_SIGMA = 0.22;
	float fade = exp(-dist * dist / (GLOW_SIGMA * GLOW_SIGMA));

	return vec4(layerColor.rgb * spotlight * glow, fill * layerColor.a * fade);
}

float osgSlug_Fragment_FadeOut(float time, float fadeBegin, float fadeEnd) {
	return 1.0 - smoothstep(fadeBegin, fadeEnd, time);
}

vec4 osgSlug_Effect_GlowSDF(
	float sdfDistance,
	float sdfRange,
	vec4 layerColor,
	float effectParam,
	out int blendMode
) {
	blendMode = 0;

	if(sdfRange <= 0.0) return vec4(0.0);

	float dist = 0.5 - sdfDistance;
	float distEm = dist * 2.0 * sdfRange;

	const float SEAM_HALF_EM = 0.005;
	float glowMask = smoothstep(-SEAM_HALF_EM, SEAM_HALF_EM, distEm);

	const float EASE_WIDTH_EM = 0.02;
	float ease = smoothstep(0.0, EASE_WIDTH_EM, distEm);

	float outerFadeEm = effectParam > 0.0 ? effectParam : sdfRange * 0.5;
	float alpha = (1.0 - smoothstep(0.0, outerFadeEm, distEm)) * glowMask * ease;

	if(alpha < 0.001) return vec4(0.0);

	return vec4(layerColor.rgb, alpha);
}

uniform float osg_SimulationTime;

// osgSlug_curveTexture/osgSlug_bandTexture/osgSlug_texWidth and SLUG_INDIRECTION_SIZE come from
// slug_lib (through the #pragma osgSlug coverage_lib pull-in below) - the same declarations a pick
// fragment shader, or a shader outside osgSlug's drawables, needs to evaluate atlas shapes.
uniform sampler2D osgSlug_gradientTexture;
uniform int osgSlug_gradientCount;
uniform int osgSlug_debugMode;
uniform bool osgSlug_textMode; // enables MSAA, stem darkening, and gamma for text layers
uniform bool osgSlug_stemDarken; // requires osgSlug_textMode; true = apply stem darkening to edge
uniform float osgSlug_gamma; // 1.0 = off, 2.2 = dark-on-light, ~0.454 = light-on-dark
// Bitmask controlling which layers are visible. Each bit corresponds to a 1-based layer index.
// 0 (default) = all layers visible. Non-zero = apply filter; discard if bit (1 << layerIndex) is clear.
uniform int osgSlug_layerMask;

// Set by ShapeDrawable's applyBlendMode() per RenderGroup. Six Porter-Duff modes (Src, SrcIn,
// SrcOut, Clear, DstIn, DstAtop) can't be expressed correctly with coverage folded into alpha -
// main() writes osgSlug_blendFactor.a for exactly those, and applyBlendMode() points
// GL_SRC1_ALPHA/GL_ONE_MINUS_SRC1_ALPHA at it only for those modes; every other mode's blend func
// never reads it.
uniform int osgSlug_blendMode;

layout(location = 0, index = 0) out vec4 color;
// Dual-source blend input (GL_ARB_blend_func_extended). Only .a is ever meaningful, and it is
// NOT one consistent quantity - it's raw coverage `c` for Src/SrcIn/SrcOut/Clear, but a
// coverage-weighted "how much of dst survives" factor (c*a + 1-c) for DstIn/DstAtop. The two
// formulas share nothing but their GL role: whatever the active mode's blend func needs in place
// of dst_alpha/src_alpha when coverage can't be safely folded into `color.a` (see Cause 3's
// Fb(c*a) != c*Fb(a) + (1-c) derivation). .rgb is unused filler.
layout(location = 0, index = 1) out vec4 osgSlug_blendFactor;

// Provides osgSlug_CoverageFill() (Slug's own analytic fill test, factored out so a pick fragment
// shader can reuse it byte-for-byte - see SHADER_LIB_COVERAGE's own comment) and, through
// slug_lib, the slug_ core with osgSlug_curveTexture/osgSlug_bandTexture/osgSlug_texWidth and
// SLUG_INDIRECTION_SIZE. Pulled in here, ahead of the SDF helpers just below, which also need
// SLUG_INDIRECTION_SIZE.
#pragma osgSlug coverage_lib

// osgSlug_SDF_Sample/Gradient/BevelNormal (+ osgSlug_sdfTexture/sdfType, the sdfTiles SSBO, and
// osgx::sdf SAMPLING,TILE - osgx_SDF_TileTexel/TileSample/TileGradient/BevelNormal) - DEFINED here
// via sdf_lib, since SHADER_FRAG is the one always-linked fragment unit; only DECLARED
// (SAMPLING_DECL,TILE_DECL) by SHADER_LIB_MASK, since GLSL rejects one function defined twice
// across a Program's shader objects. See Atlas.hpp's SHADER_LIB_SDF comment.
#pragma osgSlug sdf_lib

// slug_CalcRootCode/slug_SolveHorizPoly/slug_SolveVertPoly/slug_CalcBandLoc/slug_CalcCurveLoc/
// slug_CalcCoverage/slug_BandY/slug_BandX/slug_Render/slug_RenderText/slug_RenderStroke live in
// SHADER_LIB_SLUG and osgSlug_CoverageFill() (which calls them) in SHADER_LIB_COVERAGE, both
// pulled in via the #pragma osgSlug coverage_lib above.

// ------------------------------------------------------------------------------------------------
// slug_Heatmap
// ------------------------------------------------------------------------------------------------
vec3 slug_Heatmap(float t) {
	t = clamp(t, 0.0, 1.0);

	return t < 0.5
		? mix(vec3(0.0, 0.0, 1.0), vec3(0.0, 1.0, 0.0), t * 2.0)
		: mix(vec3(0.0, 1.0, 0.0), vec3(1.0, 0.0, 0.0), t * 2.0 - 1.0)
	;
}

// ------------------------------------------------------------------------------------------------
// slug_EmToUV
// ------------------------------------------------------------------------------------------------
vec2 slug_EmToUV(vec2 emCoord, vec4 bandTransform) {
	vec2 emOrigin = -bandTransform.zw / bandTransform.xy;
	vec2 emSize = float(SLUG_INDIRECTION_SIZE) / bandTransform.xy;

	return (emCoord - emOrigin) / emSize;
}

// ================================================================================================
// slug_ApplyDebug
// ================================================================================================
vec4 slug_ApplyDebug(slug_Shape shape, float fill, vec2 emCoord, vec4 layerColor, int iterations) {
	vec2 bandCoord = emCoord * shape.bandTransform.xy + shape.bandTransform.zw;

	int qY = clamp(int(bandCoord.y), 0, SLUG_INDIRECTION_SIZE - 1);
	int qX = clamp(int(bandCoord.x), 0, SLUG_INDIRECTION_SIZE - 1);

	ivec2 bandIdx = ivec2(
		int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + SLUG_INDIRECTION_SIZE + qX, shape.glyphLoc.y), 0).r),
		int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + qY, shape.glyphLoc.y), 0).r)
	);

	if(osgSlug_debugMode == 1) {
		bool checker = ((bandIdx.x + bandIdx.y) & 1) == 0;
		vec3 altColor = 1.0 - layerColor.rgb;

		return vec4(checker ? layerColor.rgb : altColor, fill * layerColor.a);
	}

	int bY_prev = int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + max(qY - 1, 0), shape.glyphLoc.y), 0).r);
	int bY_next = int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + min(qY + 1, SLUG_INDIRECTION_SIZE - 1), shape.glyphLoc.y), 0).r);
	int bX_prev = int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + SLUG_INDIRECTION_SIZE + max(qX - 1, 0), shape.glyphLoc.y), 0).r);
	int bX_next = int(texelFetch(osgSlug_bandTexture, ivec2(shape.glyphLoc.x + SLUG_INDIRECTION_SIZE + min(qX + 1, SLUG_INDIRECTION_SIZE - 1), shape.glyphLoc.y), 0).r);

	// dY/dX is fwidth(bandCoord) ~= INDIRECTION_SIZE / (shape's screen size in pixels) --
	// meant to antialias this highlight over ~1 screen pixel. For a shape small enough on
	// screen that this exceeds a single slot's width, smoothstep's edge1 lands outside
	// fracY/fracX's own [0,1] range and never fully decays back to 0, washing the entire
	// shape in highlight instead of a thin line at the true boundary. Clamp it to a sane
	// fraction of a slot so small shapes still get a highlight, just not one that eats the
	// whole shape.
	// smoothstep(edge0, edge1, x) is UNDEFINED per the GLSL spec when edge0 >= edge1 --
	// internally it divides by (edge1-edge0). fwidth() legitimately returns exactly 0.0
	// wherever the screen-space derivative underflows float32 precision (more likely, not
	// less, at high zoom - the true analytic change between adjacent pixels shrinks
	// continuously), which made dY/dX == 0.0 here and fed a 0/0 into smoothstep below --
	// NaN or driver-dependent garbage, then straight into mix()'s blend factor, reading as
	// per-pixel noise along the boundary. Floor it away from 0 so edge0 < edge1 always.
	float fracY = fract(bandCoord.y);
	float dY = clamp(fwidth(bandCoord.y), 1e-5, 0.15);
	float edgeY = 0.0;
	if(bandIdx.y != bY_prev) edgeY = max(edgeY, 1.0 - smoothstep(0.0, dY, fracY));
	if(bandIdx.y != bY_next) edgeY = max(edgeY, 1.0 - smoothstep(0.0, dY, 1.0 - fracY));

	float fracX = fract(bandCoord.x);
	float dX = clamp(fwidth(bandCoord.x), 1e-5, 0.15);
	float edgeX = 0.0;
	if(bandIdx.x != bX_prev) edgeX = max(edgeX, 1.0 - smoothstep(0.0, dX, fracX));
	if(bandIdx.x != bX_next) edgeX = max(edgeX, 1.0 - smoothstep(0.0, dX, 1.0 - fracX));

	float atEdge = max(edgeY, edgeX);

	// atEdge highlights a thin axis-aligned strip (the band grid line); fill's own
	// antialiasing highlights a thin strip along the shape's (generally diagonal/curved)
	// silhouette. Wherever the shape's boundary happens to run near-tangent to a grid
	// line, the grid's axis-aligned strip intersects the diagonal silhouette strip over a
	// long run instead of a point, and blending both signals at once there reads as a
	// jagged/stepped edge - even though fill itself stays perfectly smooth underneath.
	// This only ever happens where fill is already mid-antialiasing (fully inside/outside
	// pixels can't show a silhouette notch), so suppress the grid highlight there and let
	// fill's own smooth edge show through unmodified; the grid remains fully visible
	// everywhere else, including right up to the edge.
	atEdge *= abs(fill - 0.5) * 2.0;

	if(osgSlug_debugMode == 2) {
		return vec4(mix(layerColor.rgb, 1.0 - layerColor.rgb, atEdge), fill * layerColor.a);
	}

	const int maxIterations = 24;
	float t = float(iterations) / float(maxIterations);
	vec3 heatColor = slug_Heatmap(t);

	if(osgSlug_debugMode == 4) {
		return vec4(heatColor, fill * layerColor.a);
	}

	if(osgSlug_debugMode == 5) {
		return vec4(mix(heatColor, vec3(1.0), atEdge), fill * layerColor.a);
	}

	return vec4(1.0, 0.0, 1.0, fill * layerColor.a);
}

float slug_StemDarken(float coverage, float brightness, float ppem) {
	float k = mix(pow(2.0, brightness - 0.5), 1.0, smoothstep(8.0, 48.0, ppem));

	return pow(coverage, k);
}

// Defined in the linked effects or noop unit.
vec2 osgSlug_FragmentEmCoordHook(vec2 emCoord, inout vec2 emsPerPixel, int effectId, float time);
vec4 osgSlug_FragmentHook(osgSlug_FragmentHookData data);

// Early mask hook: called BEFORE slug_Render (see main() below), so it can discard fragments
// outside the mask without ever paying for Slug's curve-band loop on them. Defined in its own
// always-linked unit (see Atlas::SHADER_MASK_FRAGMENT_HOOK) whose DEFAULT implementation is the
// real mask evaluation (not a no-op like every other hook's default) - masking is automatic,
// no user-authored hook required. Returns coverage in [0,1] (invert already applied); main()
// discards below threshold and folds the surviving value into the final alpha after
// osgSlug_FragmentHook/osgSlug_FragmentExtHook run, completely unaware masking exists.
float osgSlug_MaskHook(osgSlug_MaskHookData data);

// Pre-discard hook: fires for EVERY quad fragment, even where fill < 0.001 (outside Slug's
// own coverage). This is what lets exterior-fragment effects (glow, halos) attach to a
// standard Slug drawable without a separate SDF-only program - contrast with
// osgSlug_FragmentHook(), which only ever sees fragments Slug already considers covered.
// Defined in its own always-linked unit (see Atlas::SHADER_NOOP_FRAGMENT_EXT), independent
// of osgSlug_FragmentHook's effects unit, so existing custom effects units never need to know
// this hook exists.
//
// data.sdfDistance: baked SDF/MSDF distance for this fragment (median-of-three for an MSDF atlas) -
// 0.5=edge, >0.5=interior, or -1.0 if this shape has no baked tile.
//
// Return value: STRAIGHT (non-premultiplied) alpha - rgb is the true color, alpha is coverage.
// main() premultiplies internally (osgSlug's fragment output + blend func are premultiplied
// universally) to combine this with the normal fill result; do not pre-weight rgb by alpha
// yourself.
//
// blendMode (out, callee MUST set it): how main() combines the returned color with fill.
//
// 0 = "over" - composited behind fillColor; correct for backdrops, drop shadows,
// anything that should be occluded normally by solid fill.
//
// 1 = "additive" - added directly into the result; correct for glow/bloom effects
// that should brighten the result even where fill already covers it.
//
// The noop default sets blendMode = 0 and returns vec4(0.0) - contributes nothing.
//
// data.emsPerPixel: fwidth(geom.emCoord) in the raw (untiled) coordinate space. Multiply a
// target em-space width by emsPerPixel to get a constant screen-size effect at any zoom.
vec4 osgSlug_FragmentExtHook(osgSlug_FragmentExtHookData data, out int blendMode);

void main() {
	// Below this, fill/alpha/coverage values are treated as fully transparent.
	const float COVERAGE_EPSILON = 0.001;

	// Only the six dual-source blend modes below ever read this (GL_SRC1_ALPHA/
	// GL_ONE_MINUS_SRC1_ALPHA); every other mode's blend func ignores it, so a harmless default
	// keeps every code path (including early discards/returns) a well-defined output.
	osgSlug_blendFactor = vec4(0.0);

	// Layer mask: 0 = all visible (default). Non-zero: discard if the layer's bit is clear.
	if(osgSlug_layerMask != 0 && (osgSlug_layerMask & (1 << int(geom.layerIndex + 0.5))) == 0) discard;

	slug_Shape shape = slug_Shape(fx.bandTransform, ivec2(fx.shapeData.xy), ivec2(fx.shapeData.zw));

	// fwidth on the raw varying, no discontinuities. osgSlug_FragmentEmCoordHook may scale it for
	// effects like tiling (where fract would make fwidth unreliable at tile boundaries).
	vec2 emsPerPixel = fwidth(geom.emCoord);

	// Debug: visualize the raw em-coordinate varying itself (fract(geom.emCoord) as red/green),
	// independent of slug_Render's curve-coverage math, fill, or mask state - a smooth analytic
	// sweep should render as a clean repeating gradient; visible banding/stair-stepping reveals
	// float32 precision loss introduced upstream of this point (e.g. the AA-margin push in the
	// vertex shader's main(): geom.emCoord = r.emCoord + margin.
	if(osgSlug_debugMode == 7) {
		color = vec4(fract(geom.emCoord), 0.0, 1.0);

		return;
	}

	// Early-out BEFORE slug_Render's curve-band loop: a mask that only reveals e.g. 10% of a
	// shape would otherwise still pay the full band-loop cost on the other 90% of fragments,
	// since the old design only gated osgSlug_FragmentHook's output at the very end of main(). Mask
	// coverage never depends on Slug's own fill, so it can (and now does) run first. Fragments
	// on the mask's AA boundary survive here (maskFill > 0 but < 1) and still need slug_Render's
	// real coverage - osgSlug_maskFill is folded into the final alpha further down, once
	// osgSlug_FragmentHook/osgSlug_FragmentExtHook have run.
	//
	// osgSlug_CoverageFill() (coverage_lib) does exactly this early-mask-then-Slug-fill sequence
	// - including the discard above if the mask rejects this fragment outright - and returns the
	// same `fill` main() used to compute inline here. Factored out so a pick fragment shader can
	// call the identical function instead of re-deriving Slug's own analytic coverage test.
	float osgSlug_maskFill;
	float strokeDistance;
	int iterations;
	float fill = osgSlug_CoverageFill(osgSlug_maskFill, strokeDistance, iterations);

	// Edge-only coverage adjustment for text: stem darkening and gamma correction.
	if (osgSlug_textMode && fill > 0.0 && fill < 1.0) {
		float ppem = 1.0 / max(emsPerPixel.x, emsPerPixel.y);
		float adj = fill;

		if (osgSlug_stemDarken) {
			float brightness = dot(geom.color.rgb, vec3(0.299, 0.587, 0.114));

			adj = slug_StemDarken(adj, brightness, ppem);
		}

		if(osgSlug_gamma != 1.0) adj = pow(adj, osgSlug_gamma);

		fill = adj;
	}

	vec4 effectiveColor = geom.color;

	if(fx.gradientId > 0 && osgSlug_gradientCount > 0) {
		float t;

		if(geom.gradientTransform.w == 0.0) {
			// Linear: xform = (dirX, dirY, offset, 0)
			t = dot(geom.emCoord, geom.gradientTransform.xy) + geom.gradientTransform.z;
		}

		else if(geom.gradientTransform.w > 0.0) {
			// Radial/AffineRadial: xform = B matrix (column-major mat2); meta.yz = center; meta.w = r0_norm
			vec2 d = geom.emCoord - geom.gradientMeta.yz;
			mat2 B = mat2(geom.gradientTransform);

			t = length(B * d) - geom.gradientMeta.w;
		}

		else {
			// Sweep: xform = (cx, cy, startAngle, -invArcSpan)
			float angle = atan(
				geom.emCoord.y - geom.gradientTransform.y,
				geom.emCoord.x - geom.gradientTransform.x
			);

			t = (angle - geom.gradientTransform.z) * (-geom.gradientTransform.w);
		}

		t = clamp(t, 0.0, 1.0);

		float gv = (float(fx.gradientId) - 0.5) / float(osgSlug_gradientCount);
		vec4 gc = texture(osgSlug_gradientTexture, vec2(t, gv));

		effectiveColor = vec4(gc.rgb, gc.a * geom.color.a);
	}

	// Compute sdfDistance once; -1.0 means no tile registered. Shared by fData and feData.
	float sdfDistance = osgSlug_SDF_Sample(geom.emCoord);

	// Build osgSlug_FragmentHookData once; shared by all osgSlug_FragmentHook call sites below.
	osgSlug_FragmentHookData fData;

	fData.fill = fill;
	fData.emCoord = geom.emCoord;
	fData.uv = geom.uv;
	fData.layerColor = effectiveColor;
	fData.effectId = fx.effectId;
	fData.time = osg_SimulationTime;
	fData.sdfDistance = sdfDistance;
	fData.strokeDistance = strokeDistance;
	fData.strokeRadius = fx.strokeRadius;
	fData.layerIndex = int(geom.layerIndex + 0.5) - 1;
	fData.effectParam = fx.effectParam;
	fData.emsPerPixel = emsPerPixel;

	// Draws a pixel-perfect border around the quad using true [0,1] UV coords.
	if(osgSlug_debugMode == 3) {
		vec2 uv = geom.uv;

		vec2 distToEdge = min(uv, 1.0 - uv);
		float dist = min(distToEdge.x, distToEdge.y);

		vec2 fw = fwidth(uv);
		float px = min(fw.x, fw.y);

		float onEdge = step(dist, px);

		if(fill < COVERAGE_EPSILON && onEdge < 0.01) discard;

		vec4 fillColor = osgSlug_FragmentHook(fData);

		vec4 borderColor = vec4(1.0, 0.0, 0.0, 1.0);

		color = mix(fillColor, borderColor, onEdge);

		// Fold in the mask coverage computed early in main() (see osgSlug_maskFill above), then
		// premultiply: osgSlug_FragmentHook returns straight alpha, but every draw call now uses
		// the premultiplied SrcOver blend func, mask or no mask, so this conversion always happens.
		color.a *= osgSlug_maskFill;
		color.rgb *= color.a;

		return;
	}

	// Build osgSlug_FragmentExtHookData and call the pre-discard hook.
	osgSlug_FragmentExtHookData feData;

	feData.fill = fill;
	feData.sdfDistance = sdfDistance;
	feData.strokeDistance = strokeDistance;
	feData.strokeRadius = fx.strokeRadius;
	feData.layerIndex = fData.layerIndex;
	feData.sdfRange = osgSlug_SDF_TileRange(fx.sdfTile);
	feData.emCoord = geom.emCoord;
	feData.uv = geom.uv;
	feData.layerColor = effectiveColor;
	feData.effectId = fx.effectId;
	feData.effectParam = fx.effectParam;
	feData.time = osg_SimulationTime;
	feData.emsPerPixel = emsPerPixel;

	int extBlendMode;

	vec4 extColor = osgSlug_FragmentExtHook(feData, extBlendMode);

	// Using the "half white" line helps show 3D shapes, so... leaving it in for now.
	if(fill < COVERAGE_EPSILON && extColor.a < COVERAGE_EPSILON) {
		if(osgSlug_debugMode == 6) {
			color = vec4(0.5, 0.5, 0.5, 0.5);
			color.rgb *= color.a;
		}

		else discard;
	}

	// No ext contribution (the overwhelmingly common case) - identical to pre-hook behavior.
	else if(extColor.a < COVERAGE_EPSILON) {
		color = (osgSlug_debugMode == 0 || osgSlug_debugMode == 6)
			? osgSlug_FragmentHook(fData)
			: slug_ApplyDebug(shape, fill, geom.emCoord, effectiveColor, iterations)
		;

		// See the debug-mode-3 branch above for why this always premultiplies.
		color.a *= osgSlug_maskFill;

		// Dual-source coverage output. At this point color.a == c*a (coverage times the hook's own
		// alpha, straight, pre-premultiply) - exactly what the DstIn/DstAtop formula needs before
		// color.rgb *= color.a below changes it. osgSlug_blendMode values: Src=1, SrcIn=3,
		// SrcOut=5, DstIn=4, DstAtop=8, Clear=10 - see slughorn::BlendMode.
		float osgSlug_coverage = fill * osgSlug_maskFill;

		if(
			osgSlug_blendMode == 1 || osgSlug_blendMode == 3 ||
			osgSlug_blendMode == 5 || osgSlug_blendMode == 10
		) osgSlug_blendFactor.a = osgSlug_coverage;

		else if(osgSlug_blendMode == 4 || osgSlug_blendMode == 8) {
			osgSlug_blendFactor.a = color.a + (1.0 - osgSlug_coverage);
		}

		color.rgb *= color.a;

		// Clear's out0 must be 0 regardless of the hook's color - only out1.a (coverage) carries
		// any information forward, via GL_ONE_MINUS_SRC1_ALPHA on the dst factor.
		if(osgSlug_blendMode == 10) color = vec4(0.0);
	}

	else {
		vec4 fillColor = fill < COVERAGE_EPSILON
			? vec4(0.0)
			: (
				(osgSlug_debugMode == 0 || osgSlug_debugMode == 6)
					? osgSlug_FragmentHook(fData)
					: slug_ApplyDebug(shape, fill, geom.emCoord, effectiveColor, iterations)
			)
		;

		// Combine in premultiplied space - the only space where alpha compositing/addition
		// is well-defined - and stay there: every draw call uses the premultiplied SrcOver
		// blend func now, so outPremul/outAlpha below ARE the final color, no unpremultiply/
		// re-premultiply round trip needed (osgSlug_maskFill folds straight into both).
		vec3 fillPremul = fillColor.rgb * fillColor.a;
		vec3 extPremul = extColor.rgb * extColor.a;

		vec3 outPremul;
		float outAlpha;

		// blendMode 1 = additive: brightens through fillColor too (glow/bloom).
		if(extBlendMode == 1) {
			outPremul = fillPremul + extPremul;
			outAlpha = clamp(fillColor.a + extColor.a, 0.0, 1.0);
		}

		// blendMode 0 = standard "over": fillColor occludes extColor normally.
		else {
			outPremul = fillPremul + extPremul * (1.0 - fillColor.a);
			outAlpha = fillColor.a + extColor.a * (1.0 - fillColor.a);
		}

		color = vec4(outPremul * osgSlug_maskFill, outAlpha * osgSlug_maskFill);
	}
}
)";

// See Atlas.hpp's own declaration comment. Layer-mask discard matches SHADER_FRAG's main() (a
// layer hidden via osgSlug_layerMask shouldn't be pickable either); the coverage/discard decision
// itself is entirely osgSlug_CoverageFill() (coverage_lib) - this shader adds nothing to that
// logic, only the ID lookup/packing on top of a coverage pass.
const std::string Atlas::SHADER_PICK_FRAG = R"(
#version 430 core

#pragma osgSlug fragment_emcoord

// osg_SimulationTime/osgSlug_textMode MUST be declared before the coverage_lib pragma below:
// #pragma expands to coverage_lib's SOURCE TEXT splicing in right at this line, and
// osgSlug_CoverageFill() (defined there) reads both - declaring them afterward instead compiles
// but fails to LINK ("undefined variable"), since GLSL requires declare-before-use in the final
// assembled text just like C. See SHADER_FRAG's own identical ordering for the same reason.
uniform float osg_SimulationTime;
uniform bool osgSlug_textMode;

#pragma osgSlug coverage_lib
#pragma osgx::picking encode

// osgSlug_MaskHook() (SHADER_LIB_MASK, always linked as the Program's MaskHook unit - see
// Atlas::createProgram()) only forward-declares (SAMPLING_DECL,TILE_DECL) osgx_SDF_TileSample/
// osgx_SDF_CoverageFromDistance, same as SHADER_FRAG's own comment explains: exactly one shader
// object per Program supplies the real bodies. For the default Program that's SHADER_FRAG (via
// sdf_lib); this pick Program has no SHADER_FRAG unit at all, so it pulls sdf_lib itself instead -
// otherwise linking fails with "undefined function" (osgx_SDF_TileSample/
// osgx_SDF_CoverageFromDistance), which is exactly the symptom this fixes. fragment_emcoord above
// already satisfies sdf_lib's fx.sdfTile prerequisite; the Sample/Gradient/BevelNormal bodies it
// also brings in go unused here, same as SHADER_FRAG carries effect helpers not every drawable
// uses.
#pragma osgSlug sdf_lib

// Bitmask controlling which layers are visible - same uniform/semantics as SHADER_FRAG's
// osgSlug_layerMask (see its own comment there); set identically wherever both programs are used
// on the same drawable.
uniform int osgSlug_layerMask;

// Private re-declaration of LayerBuffer (see SHADER_TYPES): needed here because this fragment
// shader's own shader object never gets SHADER_TYPES prepended (only the vertex shader does - see
// makeVertShader() in Atlas::createProgram()). GLSL requires each shader object/stage to
// redeclare the buffer blocks it uses; this is normal, not a hack - see SHADER_LIB_MASK's own
// identical redeclaration for precedent. Only used to recover transformData.w (this layer's own
// pick ID, 0 = not pickable - see ShapeDrawable::setLayerPickID()) via geom.layerIndex.
struct osgSlug_LayerData {
	vec4 color;
	vec4 gradientMeta;
	vec4 gradientTransform;
	vec4 effectData;
	vec4 transformData;
	vec4 axisX; // MUST stay member-identical to SHADER_TYPES' declaration (GL links by block
	vec4 axisY; // layout) - see the expand-removal / GPU-live margin work
};

layout(std430, binding = @osgSlug::layers@) readonly buffer LayerBuffer {
	osgSlug_LayerData layers[];
};

out vec4 fragColor;

void main() {
	if(osgSlug_layerMask != 0 && (osgSlug_layerMask & (1 << int(geom.layerIndex + 0.5))) == 0) discard;

	uint pickID = uint(layers[int(geom.layerIndex + 0.5) - 1].transformData.w + 0.5);

	if(pickID == 0u) discard;

	float maskFill;
	float strokeDistance;
	int iterations;
	float fill = osgSlug_CoverageFill(maskFill, strokeDistance, iterations);

	if(fill < 0.001) discard;

	fragColor = osgx_encodePickID(pickID);
}
)";

const std::string Atlas::SHADER_NOOP_VERTEX_HOOK = R"(
#version 430 core

#pragma osgSlug vertex

osgSlug_VertexHookResult osgSlug_VertexHook(osgSlug_VertexHookData data) {
	return osgSlug_VertexDefault(data);
}
)";

// The active FragmentHook - this default included - is the ONE unit per Program allowed to pull the
// body-bearing `fragment` pragma; its old hand-written identity osgSlug_FragmentEmCoordHook is now
// exactly what `fragment`'s merged default already provides, so it's gone rather than duplicated.
const std::string Atlas::SHADER_NOOP_FRAGMENT_HOOK = R"(
#version 430 core

#pragma osgSlug fragment

vec4 osgSlug_FragmentHook(osgSlug_FragmentHookData data) {
	return vec4(data.layerColor.rgb, data.fill * data.layerColor.a);
}
)";

// FragmentExtHook is always linked as its own shader unit alongside whichever FragmentHook is
// active (see Atlas.hpp) - it must use the interface-only `fragment_emcoord`, never the
// body-bearing `fragment`, or it collides with that FragmentHook's own osgSlug_FragmentEmCoordHook.
const std::string Atlas::SHADER_NOOP_FRAGMENT_EXT_HOOK = R"(
#version 430 core

#pragma osgSlug fragment_emcoord

vec4 osgSlug_FragmentExtHook(osgSlug_FragmentExtHookData data, out int blendMode) {
	blendMode = 0;

	return vec4(0.0);
}
)";

// ================================================================================================
// Scanline Sweeper library + shaders
// ================================================================================================

// Pure-math GLSL library. Include with #pragma osgSlug scanline_lib.
// Translated from the HLSL reference implementation in Rook & Possum (2026) ?8.
const std::string Atlas::SHADER_LIB_SCANLINE = R"(
vec2 scanline_evaluate_bezier(vec2 p0, vec2 p1, vec2 p2, float t) {
	vec2 a = mix(p0, p1, t);
	vec2 b = mix(p1, p2, t);
	return mix(a, b, t);
}

// Preconditions (caller-enforced): c0 <= target <= c2; curve is monotonic (c0 <= c1 <= c2).
// qa: second-degree coefficient of the 1-D quadratic in the chosen dimension.
float scanline_intersect_monotonic(float qa, float c0, float c1, float c2, float target) {
	if (abs(qa) < 1e-3) return (target - c0) / (c2 - c0);
	float qb = fma(2.0, c1, -2.0 * c0);
	float qc = c0 - target;
	float d = fma(qb, qb, -4.0 * qa * qc);
	float sqrtd = d < 0.0 ? 0.0 : sqrt(d);
	float inv2a = 0.5 / qa;
	return fma(-qb, inv2a, sign(c2 - c0) * sqrtd * inv2a);
}

// Returns the signed swept-area contribution of one monotonic quadratic Bezier curve.
// size: pixel-window size in em-space (from dFdx/dFdy of v_emCoord)
// offset: lower-left corner of the pixel window in em-space
// p0..p2: monotonic quadratic control points - all(p0 <= p1) and all(p1 <= p2) in both axes
// Accumulate the return values for all curves, then divide by (size.x * size.y) -> coverage [0,1].
float scanline_sweep(vec2 size, vec2 offset, vec2 p0, vec2 p1, vec2 p2) {
	// Discard curves entirely above or below the scanline.
	if (max(p0.y, p2.y) <= offset.y || min(p0.y, p2.y) >= offset.y + size.y) return 0.0;

	vec2 delta = p2 - p0;

	// Horizontal curves (all y equal) contribute zero signed area.
	if (abs(delta.y) < 1e-6) return 0.0;

	// Shift to a coordinate system with the window at the origin.
	p0 -= offset;
	p1 -= offset;
	p2 -= offset;

	// Fast path: strictly vertical segments (common in many fonts).
	if (p0.x == p1.x && p0.x == p2.x) {
		if (p0.x >= size.x) return 0.0;
		float vTop = min(max(p0.y, p2.y), size.y);
		float vBot = max(min(p0.y, p2.y), 0.0);
		float h = vTop - vBot;
		float base = min(size.x, size.x - p0.x);
		return sign(delta.y) * base * h;
	}

	// Second-degree coefficient for the y quadratic; find t at top and bottom of window.
	float qa = fma(-2.0, p1.y, p0.y + p2.y);
	float bt = scanline_intersect_monotonic(qa, p0.y, p1.y, p2.y, 0.0);
	float tt = scanline_intersect_monotonic(qa, p0.y, p1.y, p2.y, size.y);

	// v_min_t/v_max_t: t-values where the curve enters and exits the y window.
	float v_min_t = delta.y > 0.0 ? bt : tt;
	float v_max_t = delta.y > 0.0 ? tt : bt;

	vec2 v_min = scanline_evaluate_bezier(p0, p1, p2, clamp(v_min_t, 0.0, 1.0));
	vec2 v_max = scanline_evaluate_bezier(p0, p1, p2, clamp(v_max_t, 0.0, 1.0));

	// Fast paths for curves entirely left or right of the window within the scanline.
	if (max(v_min.x, v_max.x) <= 0.0) return (v_max.y - v_min.y) * size.x;
	if (min(v_min.x, v_max.x) >= size.x) return 0.0;

	// Solve for horizontal window crossings.
	qa = fma(-2.0, p1.x, p0.x + p2.x);

	float h_min_t;
	float h_max_t;

	// Packed check vector: (lower_x_bound, upper_x_bound, target_x, t_at_lower_x_bound).
	// Components depend on the horizontal direction of travel.
	vec4 h_check = delta.x > 0.0
		? vec4(p0.x, p2.x, 0.0, 0.0)
		: vec4(p2.x, p0.x, size.x, 1.0)
	;

	// TODO: This (and the block below) need some love. This is ghetto.
	if (h_check.x >= h_check.z) h_min_t = h_check.w;

	else if (h_check.y <= h_check.z) h_min_t = 1.0 - h_check.w;

	else h_min_t = scanline_intersect_monotonic(qa, p0.x, p1.x, p2.x, h_check.z);

	h_check.z = size.x - h_check.z;

	// TODO: This (and the block above) need some love. This is ghetto.
	if (h_check.x >= h_check.z) h_max_t = h_check.w;

	else if (h_check.y <= h_check.z) h_max_t = 1.0 - h_check.w;

	else h_max_t = scanline_intersect_monotonic(qa, p0.x, p1.x, p2.x, h_check.z);

	// Combined t-range clipped to [0, 1].
	float min_t = clamp(max(v_min_t, h_min_t), 0.0, 1.0);
	float max_t = clamp(min(v_max_t, h_max_t), 0.0, 1.0);

	// Reuse precomputed boundary evaluations where possible.
	vec2 q0 = v_min_t >= h_min_t ? v_min : scanline_evaluate_bezier(p0, p1, p2, min_t);
	vec2 q1 = v_max_t <= h_max_t ? v_max : scanline_evaluate_bezier(p0, p1, p2, max_t);

	float coverage = 0.0;

	if (min_t > 0.0 && delta.x > 0.0) {
		// Curve enters from the left edge: integrate the left rectangle below entry.
		float h = delta.y > 0.0
			? q0.y - max(0.0, p0.y)
			: min(size.y, p0.y) - q0.y
		;
		coverage = sign(delta.y) * h * size.x;
	}

	if (max_t < 1.0 && delta.x < 0.0) {
		// Curve exits on the left edge: integrate the left rectangle above exit.
		float h = delta.y > 0.0
			? min(size.y, p2.y) - q1.y
			: q1.y - max(0.0, p2.y)
		;
		coverage += sign(delta.y) * h * size.x;
	}

	// Trapezoidal approximation for the curve segment inside the window.
	float h = q1.y - q0.y;
	float b = fma(-0.5, q0.x + q1.x, size.x);
	coverage += b * h;

	return coverage;
}
)";

const std::string Atlas::SHADER_SCANLINE_VERT = R"(
#version 430 core

layout(location = 0) in vec4 a_position; // xy = world-space 2D position
layout(location = 1) in vec4 a_emCoord; // xy = em-space coordinate (glyph units)
layout(location = 2) in vec4 a_curveRange; // x = curveStart, y = curveCount (as floats)
layout(location = 3) in vec4 a_layerColor; // per-layer RGBA

uniform mat4 osg_ModelViewProjectionMatrix;

out vec2 v_emCoord;
flat out vec2 v_curveRange;
flat out vec4 v_layerColor;

void main() {
	v_emCoord = a_emCoord.xy;
	v_curveRange = a_curveRange.xy;
	v_layerColor = a_layerColor;
	gl_Position = osg_ModelViewProjectionMatrix * vec4(a_position.xy, 0.0, 1.0);
}
)";

// Unexpanded; ScanlineDrawable expands its pragmas when it builds its Program.
const std::string Atlas::SHADER_SCANLINE_FRAG = R"(
#version 430 core

#pragma osgSlug scanline_lib

in vec2 v_emCoord;
flat in vec2 v_curveRange;
flat in vec4 v_layerColor;

uniform sampler2D u_scanlineTex;
uniform int u_texWidth;

out vec4 fragColor;

void main() {
	int curveStart = int(v_curveRange.x);
	int curveCount = int(v_curveRange.y);

	vec2 emCoord = v_emCoord;
	vec2 size = fwidth(emCoord);
	vec2 offset = emCoord - size * 0.5;
	float winArea = size.x * size.y;
	float coverage = 0.0;

	for (int i = 0; i < curveCount; i++) {
		int base = curveStart + i * 2;
		vec4 t0 = texelFetch(u_scanlineTex, ivec2(base % u_texWidth, base / u_texWidth), 0);
		vec4 t1 = texelFetch(u_scanlineTex, ivec2((base + 1) % u_texWidth, (base + 1) / u_texWidth), 0);
		vec2 p0 = t0.xy, p1 = t0.zw, p2 = t1.xy;

		// AABB y-cull (scanline_sweep also does this; saved here as an early-out).
		if (max(p0.y, p2.y) <= offset.y || min(p0.y, p2.y) >= offset.y + size.y) continue;
		// Right-side x-cull only; curves to the left still contribute swept area.
		if (min(p0.x, p2.x) >= offset.x + size.x) continue;

		coverage += scanline_sweep(size, offset, p0, p1, p2);
	}

	float alpha = clamp(coverage / winArea, 0.0, 1.0);
	fragColor = vec4(v_layerColor.rgb, v_layerColor.a * alpha);
}
)";

// osgx_SDF_* (via #pragma osgx::sdf SHAPES, see osgx/SDF.hpp) - closed-form signed distance
// functions (negative = inside). Used to live here as osgSlug_SDF_* - extracted to osgx
// 2026-09-18, since every one of those functions was already pure math with zero dependency on
// osgSlug's own state. Two names changed to match slughorn::Mask::Type's own vocabulary:
// osgSlug_SDF_Box -> osgx_SDF_Rect, osgSlug_SDF_Pie -> osgx_SDF_Arc.
// osgSlug_Mask_* - coverage helpers + full osgSlug_mask dispatcher (genuinely osgSlug-specific -
// stayed here).
//
// Opt-in via: #pragma osgSlug mask_lib
//
// Prerequisites: #pragma osgSlug fragment_emcoord (or fragment) - for osgSlug_MaskData /
// osgSlug_FragmentHookData.
//
// Requires #version 430: the LayerBuffer re-declaration below is a `buffer` (SSBO) block,
// illegal pre-4.30 - something any hook using mask_lib must declare correctly.
//
// Its own #pragma osgx::sdf line below is expanded wherever "mask_lib" is pulled in (library
// sources are expanded recursively).
const std::string Atlas::SHADER_LIB_MASK = R"(

// Private re-declaration of LayerBuffer (see SHADER_TYPES): needed here because this fragment
// hook's shader object never gets SHADER_TYPES prepended (that only happens for the vertex
// shader - see makeVertShader() in Atlas::createProgram()). GLSL requires each shader
// object/stage to redeclare the buffer blocks it uses; this is normal, not a hack. Only used
// to recover transformData.xy (each layer's own canvas-space origin) via geom.layerIndex,
// which osgSlug_Mask_CoverageFor's callers need and osgSlug_MaskData deliberately does not
// carry (see its comment in SHADER_LIB_FRAGMENT).
struct osgSlug_LayerData {
	vec4 color;
	vec4 gradientMeta;
	vec4 gradientTransform;
	vec4 effectData;
	vec4 transformData;
	vec4 axisX; // MUST stay member-identical to SHADER_TYPES' declaration (GL links by block
	vec4 axisY; // layout) - see the expand-removal / GPU-live margin work
};

layout(std430, binding = @osgSlug::layers@) readonly buffer LayerBuffer {
	osgSlug_LayerData layers[];
};

// This fragment's own layer's canvas-space origin. Exposed as a function (not just the
// LayerBuffer declaration above) so OTHER hooks that only need this one value - e.g. a custom
// debug/visualization hook - can forward-declare and call it without redeclaring LayerBuffer
// themselves. Redeclaring LayerBuffer a second time would be harmless (declarations, unlike
// function bodies, may repeat verbatim across shader objects linked into one Program), but
// pulling in the whole mask pragma library an entire second time to get it is NOT harmless:
// that library also pulls in every osgx_SDF_*/osgSlug_Mask_* function BODY below, and GLSL
// rejects the same function being defined twice across linked shader objects of one stage --
// exactly the trap osgslug-mask.cpp's --debug-msdf hook hit before this helper existed.
vec2 osgSlug_Mask_LayerOrigin() {
	return layers[int(geom.layerIndex + 0.5) - 1].transformData.xy;
}

// osgx_SDF_TileTexel/TileSample (osgx/SDF.hpp), DECLARED here (TILE_DECL) since their real
// bodies live in SHADER_LIB_SDF (sdf_lib, which also owns osgSlug_sdfTexture/osgSlug_sdfType) -
// pulled into whichever Program's always-linked main fragment unit this MaskHook ends up linked
// alongside (SHADER_FRAG or SHADER_PICK_FRAG). A mask's baked tile lives in the very same atlas
// texture every glyph/shape already samples, so this shader object needs neither a second texture
// unit nor its own copy of the SDF-type branch - just osgSlug_sdfTexture/sdfType, passed through
// explicitly (TILE's functions own no uniforms of their own, unlike the old osgSlug_SDF_TileTexel/
// TileSample which hid texture access inside their own bodies). Unlike a function body, a uniform
// declaration must repeat verbatim in every shader object that directly references it - same
// requirement as LayerBuffer's own redeclaration above - so this shader object redeclares both
// here rather than relying on sdf_lib's copy. rect/frame are the tile's osgSlug_AtlasShapeData
// fields, mirrored into osgSlug_mask (see osgSlug_MaskData).
//
// Gated the same as sdf_lib (OSGSLUG_WITH_SDF, see its own comment) - a mask of type SDFTile can't
// exist at all on an Atlas with no baked tiles, so osgSlug_Mask_CoverageFor's SDFTile branch and
// osgSlug_Mask_DebugTile below fall back to trivial "no tile" bodies instead, needing neither the
// uniforms nor TILE_DECL.
#pragma import_defines ( OSGSLUG_WITH_SDF )

#ifdef OSGSLUG_WITH_SDF
uniform sampler2D osgSlug_sdfTexture;
uniform int osgSlug_sdfType; // 0 = SDF (read .r), 1 = MSDF (median of .rgb)
#endif
//
// SHAPES: osgx_SDF_Circle/Rect/Capsule/Arc/ArcBand/Rotate/Hexagon/Octagon/Star.
// SAMPLING_DECL: declarations of osgx_SDF_Median/ScreenPixelRange/CoverageFromDistance - the
// baked-tile branch of osgSlug_Mask_CoverageFor uses CoverageFromDistance (Median is not needed:
// osgx_SDF_TileSample already reduces the tile's texel to one scalar for either SDF type, and
// ScreenPixelRange is unused: this file already has an em-space screen scale, emsPerPixel).
// TILE_DECL: declarations of osgx_SDF_TileTexel/TileSample/TileGradient/BevelNormal (only the
// first two are actually called below; the rest cost nothing unused). Pulled only under
// OSGSLUG_WITH_SDF - without a baked tile there's nothing for TILE_DECL's bodies to be defined
// against (sdf_lib's own #else branch declares no osgx::sdf TILE content at all). See osgx/SDF.hpp.
//
// The DEFINITIONS (SAMPLING,TILE) live in SHADER_LIB_SDF (sdf_lib), pulled into whichever
// Program's always-linked main fragment unit needs them (SHADER_FRAG or SHADER_PICK_FRAG): GLSL
// rejects one function defined twice across the shader objects of one Program, so every other
// library/hook that needs these functions pulls in the _DECL twins instead.
#ifdef OSGSLUG_WITH_SDF
#pragma osgx::sdf SHAPES,SAMPLING_DECL,TILE_DECL
#else
#pragma osgx::sdf SHAPES,SAMPLING_DECL
#endif

// --- Mask helpers ---

// 1-pixel AA ramp from a signed distance (dist < 0 = inside). emsPerPixel should be
// data.emsPerPixel (computed once in main(), and possibly overridden by the drawable flavor -
// see osgSlug_FragmentHookData.emsPerPixel's comment) rather than a fresh fwidth() call here.
float osgSlug_Mask_Coverage(float dist, vec2 emsPerPixel) {
	float px = max(emsPerPixel.x, emsPerPixel.y);
	return clamp(0.5 - dist / px, 0.0, 1.0);
}

// The em-space point (in the tile shape's own frame) that canvasCoord maps to: subtract the canvas
// position of the shape's em origin, then undo the mask's scale about the tile's own center (the
// center of the baked rect, in em - the rect is padded evenly around the shape, so that is the
// shape's own bbox center too).
vec2 osgSlug_Mask_TileEm(vec2 canvasCoord) {
	float scale = max(osgSlug_mask.params.z, 1e-6);
	vec2 center = osgSlug_mask.sdfFrame.xy + osgSlug_mask.sdfRect.zw * (0.5 / osgSlug_mask.sdfFrame.z);
	vec2 em = canvasCoord - osgSlug_mask.params.xy;

	return center + (em - center) / scale;
}

bool osgSlug_Mask_InsideTile(vec2 tileEm) {
	vec2 t = (tileEm - osgSlug_mask.sdfFrame.xy) * osgSlug_mask.sdfFrame.z;

	return all(greaterThanEqual(t, vec2(0.0))) && all(lessThanEqual(t, osgSlug_mask.sdfRect.zw));
}

// Debug-only: the raw baked tile texel (.rgb: all three channels of an MSDF, .r only for a plain
// SDF) at a canvas-space coordinate, before any reconstruction, or vec3(-1.0) if there's no tile
// or canvasCoord falls outside its baked extent. NOT called by the automatic
// osgSlug_MaskHook() pipeline below - osgSlug_MaskHook returns a coverage float, which has no room
// for a raw-tile preview. Call this instead from your own FragmentExtHook/FragmentHook when you
// want to visualize a baked mask's tile directly (e.g. the --debug-tile flag in osgslug-mask.cpp).
// Forward-declare it (`vec3 osgSlug_Mask_DebugTile(vec2 canvasCoord);`) plus the ordinary
// fragment-data pragma - do NOT also pull in the mask pragma library in that hook: this function's
// BODY is already linked in via the always-present MaskHook shader object, and
// GLSL rejects the same function being defined twice across shader objects linked into one
// Program. See osgslug-mask.cpp's HOOK_DEBUG_TILE for the working pattern.
vec3 osgSlug_Mask_DebugTile(vec2 canvasCoord) {
#ifdef OSGSLUG_WITH_SDF
	if(osgSlug_mask.type != 0 || osgSlug_mask.sdfRect.z <= 0.0) return vec3(-1.0);

	vec2 tileEm = osgSlug_Mask_TileEm(canvasCoord);

	if(!osgSlug_Mask_InsideTile(tileEm)) return vec3(-1.0);

	return osgx_SDF_TileTexel(osgSlug_sdfTexture, osgSlug_mask.sdfRect, osgSlug_mask.sdfFrame, tileEm);
#else
	return vec3(-1.0);
#endif
}

// Coverage-only mask evaluation: reads osgSlug_mask, returns maskFill in [0,1] (invert already
// applied). No discard, no color - callers decide what to do with the result. This is what
// lets it run BEFORE slug_Render (see osgSlug_MaskHook below, called early in main()) as
// well as feed the post-slug_Render alpha gate at the end of main() - one computation, two
// call sites, instead of the old osgSlug_Mask_Evaluate/osgSlug_Mask_Apply pair that both
// recomputed coverage AND replaced osgSlug_FragmentHook's color output outright.
float osgSlug_Mask_CoverageFor(vec2 canvasCoord, vec2 emsPerPixel) {
	// Null sentinel (Atlas::getNullMask(), bound whenever a RenderGroup has no real mask) --
	// always fully unmasked. Checked BEFORE invert: a "no mask" state must never invert to
	// "hide everything."
	if(osgSlug_mask.type < 0) return 1.0;

	float maskFill;

	if(osgSlug_mask.type == 0) { // SDFTile - baked tile sample
#ifdef OSGSLUG_WITH_SDF
		// No tile baked at all, or canvasCoord outside the tile's extent: no distance data exists
		// there, but the tile is padded by its range beyond the shape's true bounds, so "outside"
		// reliably means "outside the shape." Treated as maskFill = 0.0, NOT a discard: an
		// unconditional discard here would run before invert is ever applied below, silently making
		// invert a no-op. Procedural types (Circle/Rect/etc.) never hit this at all: their SDF
		// formulas are closed-form and valid everywhere, so this brings a tile's invert behavior in
		// line with them instead of being a discard-shaped exception.
		vec2 tileEm = osgSlug_Mask_TileEm(canvasCoord);

		if(osgSlug_mask.sdfRect.z <= 0.0 || !osgSlug_Mask_InsideTile(tileEm)) {
			maskFill = 0.0;
		}
		else {
			float maskSd = osgx_SDF_TileSample(
				osgSlug_sdfTexture, osgSlug_mask.sdfRect, osgSlug_mask.sdfFrame, tileEm, osgSlug_sdfType
			);
			// The tile's distance range is 2 * range em wide (sdfFrame.w = range) - times the mask's
			// scale, in canvas units - so this is how many SCREEN pixels it spans at this fragment:
			// the same quantity osgx_SDF_ScreenPixelRange() derives from texture-space derivatives,
			// here computed from emsPerPixel instead.
			float screenPixelRange = max(
				2.0 * osgSlug_mask.sdfFrame.w * max(osgSlug_mask.params.z, 1e-6) / max(emsPerPixel.x, emsPerPixel.y),
				1.0
			);
			maskFill = osgx_SDF_CoverageFromDistance(maskSd, screenPixelRange);
		}
#else
		// This Atlas never baked an SDF/MSDF tile at all - a mask of type SDFTile can't
		// legitimately exist here (see Atlas::requestSDF()/createDefaultStateSet()), so there's no
		// real case to fall back on other than "fully masked away."
		maskFill = 0.0;
#endif
	}

	else if(osgSlug_mask.type == 1) { // Circle
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Circle(canvasCoord, osgSlug_mask.params.xy, osgSlug_mask.params.z),
			emsPerPixel
		);
	}

	else if(osgSlug_mask.type == 2) { // Rect
		vec2 center = osgSlug_mask.params.xy + osgSlug_mask.params.zw * 0.5;
		vec2 halfExt = osgSlug_mask.params.zw * 0.5;
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Rect(canvasCoord, center, halfExt),
			emsPerPixel
		);
	}

	else if(osgSlug_mask.type == 3) { // Capsule
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Capsule(
				canvasCoord,
				osgSlug_mask.params.xy,
				osgSlug_mask.params.zw,
				osgSlug_mask.params2.x
			),
			emsPerPixel
		);
	}

	else if(osgSlug_mask.type == 4) { // Arc - filled pie sector
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Arc(
				canvasCoord,
				osgSlug_mask.params.xy,
				osgSlug_mask.params.z,
				osgSlug_mask.params.w,
				osgSlug_mask.params2.x
			),
			emsPerPixel
		);
	}

	else if(osgSlug_mask.type == 5) { // ArcBand - stroked arc
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_ArcBand(
				canvasCoord,
				osgSlug_mask.params.xy,
				osgSlug_mask.params.z,
				osgSlug_mask.params.w,
				osgSlug_mask.params2.x,
				osgSlug_mask.params2.y
			),
			emsPerPixel
		);
	}

	else if(osgSlug_mask.type == 6) { // Hexagon
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Hexagon(
				canvasCoord,
				osgSlug_mask.params.xy,
				osgSlug_mask.params.z,
				osgSlug_mask.params.w
			),
			emsPerPixel
		);
	}

	else if(osgSlug_mask.type == 7) { // Octagon
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Octagon(
				canvasCoord,
				osgSlug_mask.params.xy,
				osgSlug_mask.params.z,
				osgSlug_mask.params.w
			),
			emsPerPixel);
	}

	else { // Star (type == 8)
		maskFill = osgSlug_Mask_Coverage(
			osgx_SDF_Star(
				canvasCoord,
				osgSlug_mask.params.xy,
				osgSlug_mask.params.z,
				osgSlug_mask.params.w,
				osgSlug_mask.params2.x,
				osgSlug_mask.params2.y
			),
			emsPerPixel);
	}

	if(osgSlug_mask.invert) maskFill = 1.0 - maskFill;

	return maskFill;
}
)";

// Default (always-linked, NOT opt-in) implementation of the osgSlug_MaskHook early hook --
// see main()'s call site in SHADER_FRAG and osgSlug_MaskHookData's comment. Unlike
// SHADER_NOOP_FRAGMENT_HOOK/SHADER_NOOP_FRAGMENT_EXT_HOOK, this default is NOT a no-op: it IS
// the real mask coverage evaluation, so masking works automatically the moment
// CompositeShape.mask is set, without any user-authored hook. A power user can still override
// MaskHook (e.g. for custom clip logic) exactly like FragmentHook/FragmentExtHook.
//
// Requires #version 430: mask_lib's private LayerBuffer redeclaration is a `buffer` (SSBO)
// block, illegal pre-4.30. (All other fragment-stage shader strings in this file are also
// 430 now, post-GL3-removal, but this is the one that actually needs it.)
// MaskHook is always linked as its own shader unit alongside whichever FragmentHook is active -
// interface-only `fragment_emcoord`, never the body-bearing `fragment` (same reasoning as
// SHADER_NOOP_FRAGMENT_EXT_HOOK above).
const std::string Atlas::SHADER_MASK_FRAGMENT_HOOK = R"(
#version 430 core

#pragma osgSlug fragment_emcoord
#pragma osgSlug mask_lib

float osgSlug_MaskHook(osgSlug_MaskHookData data) {
	// osgSlug_Mask_CoverageFor() also checks this internally, but checking here first skips the
	// LayerBuffer read below (see mask_lib's private redeclaration) whenever nothing is masked -
	// the common case for most drawables most of the time.
	if(osgSlug_mask.type < 0) return 1.0;

	vec2 canvasCoord = data.emCoord + osgSlug_Mask_LayerOrigin();

	return osgSlug_Mask_CoverageFor(canvasCoord, data.emsPerPixel);
}
)";

// createDecalProgram()'s default MaskHook (see Atlas.hpp's declaration comment for the full
// LayerBuffer/DecalLayerBuffer mismatch reasoning). data.uv is the decal quad's own [0,1]
// tangent-plane position (see SHADER_VERT_DECAL/geom.uv) - centering it to match the vertex
// shader's own lu-0.5/lv-0.5 convention gives exactly the coordinate space a face-outline mask
// (built via Canvas::mask() in that same centered [-0.5,0.5] space) should be authored in.
const std::string Atlas::SHADER_MASK_FRAGMENT_HOOK_DECAL = R"(
#version 430 core

#pragma osgSlug fragment_emcoord
#pragma osgSlug mask_lib

float osgSlug_MaskHook(osgSlug_MaskHookData data) {
	return osgSlug_Mask_CoverageFor(data.uv - vec2(0.5), data.emsPerPixel);
}
)";

// ================================================================================================
// State-set builders
// ================================================================================================

osg::Program* Atlas::createProgram(const ProgramSpec& spec, const HookList& hooks) {
	const std::string* vertEffects = &SHADER_NOOP_VERTEX_HOOK;
	const std::string* fragExt = &SHADER_NOOP_FRAGMENT_EXT_HOOK;
	const std::string* fragEffects = spec.fragHook.empty() ? &SHADER_NOOP_FRAGMENT_HOOK : &spec.fragHook;
	const std::string* maskHook = spec.maskHook.empty() ? &SHADER_MASK_FRAGMENT_HOOK : &spec.maskHook;

	for(const auto& [hook, src] : hooks) {
		if(hook == VertexHook) vertEffects = &src;
		else if(hook == FragmentHook) fragEffects = &src;
		else if(hook == FragmentExtHook) fragExt = &src;
		else if(hook == MaskHook) maskHook = &src;
	}

	auto* program = new osg::Program();

	// SHADER_FRAG and SHADER_PICK_FRAG both declare osgSlug_MaskBlock at this named
	// Library slot. GLSL's layout(binding=...) establishes the GL binding, while this
	// also records it in OSG's Program bookkeeping after link.
	if(!spec.fragMain.empty()) {
		program->addBindUniformBlock(
			"osgSlug_MaskBlock",
			osgx::Library::instance().bindings().get("osgSlug::mask")
		);
	}

	// The vertex hook unit gets the SAME `types` splice as the main unit: a hook is free to read
	// whatever SSBO/struct vocabulary its host pipeline declares, and a hook that ignores it costs
	// nothing but a few unused declarations.
	program->addShader(makeVertShader(spec.vertMain, spec.types));
	program->addShader(makeVertShader(*vertEffects, spec.types));

	// An empty fragMain means the caller links its own private fragment stage (PathDrawable's
	// Miter mode) - it has no osgSlug_FragmentHook/FragmentExtHook/MaskHook entry points to
	// substitute and reads no osgSlug_MaskBlock, so none of the fragment machinery below applies.
	if(!spec.fragMain.empty()) {
		program->addShader(osgx::cachedShader(osg::Shader::FRAGMENT, osgx::resolveShaderLibs(spec.fragMain)));
		program->addShader(osgx::cachedShader(osg::Shader::FRAGMENT, osgx::resolveShaderLibs(*fragEffects)));
		program->addShader(osgx::cachedShader(osg::Shader::FRAGMENT, osgx::resolveShaderLibs(*fragExt)));
		program->addShader(osgx::cachedShader(osg::Shader::FRAGMENT, osgx::resolveShaderLibs(*maskHook)));
	}

	return program;
}

osg::Program* Atlas::createDefaultProgram(const HookList& hooks) {
	return createProgram({.vertMain = SHADER_VERT, .types = SHADER_TYPES, .fragMain = SHADER_FRAG}, hooks);
}

osg::Program* Atlas::createPickProgram(const HookList& hooks) {
	return createProgram({.vertMain = SHADER_VERT, .types = SHADER_TYPES, .fragMain = SHADER_PICK_FRAG}, hooks);
}

osg::StateSet* Atlas::createDefaultStateSet(HookList hooks) const {
	auto* ss = new osg::StateSet();

	ss->setAttributeAndModes(createDefaultProgram(hooks), osg::StateAttribute::ON);

	// Ambient default: the null sentinel, so every fragment shader linking SHADER_FRAG can read
	// osgSlug_mask unconditionally. Child drawables that bind a real RenderMask (ShapeDrawable's
	// slow path) override this per-group at draw time and restore it afterward - see
	// ShapeDrawable::drawImplementation(). Attached here (not just imperatively) so drawables
	// that never touch masking at all (the fast path, DecalDrawable, etc.) still have something
	// valid bound via ordinary StateSet inheritance.
	ss->setAttributeAndModes(getNullMask()->getBinding(), osg::StateAttribute::ON);
	addSamplerUniforms(ss);

	auto& slots = osgx::Library::instance().bindings();

	// One SDF type per Atlas (slughorn::Atlas::SDF::Config::type): 0 = SDF (read .r), 1 = MSDF (median).
	ss->addUniform(new osg::Uniform(
		"osgSlug_sdfType",
		getSDF().config.type == slughorn::Atlas::SDF::Type::MSDF ? 1 : 0
	));
	ss->addUniform(new osg::Uniform(
		"osgSlug_gradientCount",
		static_cast<int>(getGradients().size())
	));
	ss->addUniform(new osg::Uniform(
		"osgSlug_texWidth",
		static_cast<int>(std::countr_zero(getTextureWidth()))
	));
	ss->addUniform(new osg::Uniform("osgSlug_emTile", osg::Vec2(1.0f, 1.0f)));
	// Pre-first-cull fallback only; kept live per-frame by Atlas's ViewportUniformCallback
	// (see Atlas::packTextures()). SHADER_VERT's pixel-denominated AA margin reads this.
	ss->addUniform(new osg::Uniform("osgSlug_viewport", osg::Vec2(1280.0f, 720.0f)));
	ss->setTextureAttributeAndModes(
		slots.get("osgSlug::atlas.curve"),
		_curveTexture,
		osg::StateAttribute::ON
	);

	ss->setTextureAttributeAndModes(
		slots.get("osgSlug::atlas.band"),
		_bandTexture,
		osg::StateAttribute::ON
	);

	if(_gradientTexture.valid()) ss->setTextureAttributeAndModes(
		slots.get("osgSlug::atlas.gradient"),
		_gradientTexture,
		osg::StateAttribute::ON
	);

	if(_sdfTexture.valid()) {
		ss->setTextureAttributeAndModes(
			slots.get("osgSlug::atlas.sdf"),
			_sdfTexture,
			osg::StateAttribute::ON
		);

		// Opt-in gate for every #ifdef OSGSLUG_WITH_SDF block in sdf_lib/mask_lib (Atlas.shaders.cpp) -
		// an Atlas that never baked a single SDF/MSDF tile shouldn't pay for the tile-sampling
		// uniforms/SSBO/branches at all, not just have them declared-but-unused. #pragma
		// import_defines(OSGSLUG_WITH_SDF) in each shader object pulls this in from whatever
		// StateSet ends up bound (inherited down the scene graph like any other StateSet
		// attribute - the pick Program's own StateSet, layered on top of this one, gets it too).
		ss->setDefine("OSGSLUG_WITH_SDF");
	}

	if(_shapeBuffer.valid() && _shapeBuffer->getTotalDataSize() > 0) {
		ss->setAttributeAndModes(
			new osg::ShaderStorageBufferBinding(
				slots.get("osgSlug::atlas.shapes"),
				_shapeBuffer,
				0,
				_shapeBuffer->getTotalDataSize()
			),
			osg::StateAttribute::ON
		);
	}

	// SDF-only tile table, its own binding so nothing above had to grow (see SHADER_FRAG's
	// osgSlug_SDFTile).
	if(_sdfTileBuffer.valid() && _sdfTileBuffer->getTotalDataSize() > 0) {
		ss->setAttributeAndModes(
			new osg::ShaderStorageBufferBinding(
				slots.get("osgSlug::atlas.sdfTiles"),
				_sdfTileBuffer,
				0,
				_sdfTileBuffer->getTotalDataSize()
			),
			osg::StateAttribute::ON
		);
	}

	// Pattern table, gated like the SDF tiles: an Atlas without patterns compiles none of
	// coverage_lib's pattern code (OSGSLUG_WITH_PATTERNS).
	if(_patternBuffer.valid() && _patternBuffer->getTotalDataSize() > 0) {
		ss->setAttributeAndModes(
			new osg::ShaderStorageBufferBinding(
				slots.get("osgSlug::atlas.patterns"),
				_patternBuffer,
				0,
				_patternBuffer->getTotalDataSize()
			),
			osg::StateAttribute::ON
		);

		ss->setDefine("OSGSLUG_WITH_PATTERNS");
	}

	ss->setMode(GL_BLEND, osg::StateAttribute::ON);
	// Premultiplied SrcOver, universally: every draw call (masked or not) writes premultiplied
	// color out of main() now, so there is exactly one blend func for the whole pipeline. See
	// main()'s tail for where the conversion from osgSlug_FragmentHook's straight-alpha return
	// value actually happens.
	ss->setAttributeAndModes(new osg::BlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
	ss->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
	ss->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);

	if(auto dm = getEnv<int>("DEBUG", 0); dm) ss->addUniform(new osg::Uniform(
		"osgSlug_debugMode",
		dm
	));

	return ss;
}

osg::Program* Atlas::createDecalProgram(HookList hooks) const {
	// Inject only SHADER_ATLAS_TYPES; the decal shader declares osgSlug_DecalLayerData at the
	// osgSlug::layers slot itself, in place of the standard osgSlug_LayerData.
	return createProgram(
		{
			.vertMain = SHADER_VERT_DECAL,
			.types = SHADER_ATLAS_TYPES,
			.fragMain = SHADER_FRAG,
			.maskHook = SHADER_MASK_FRAGMENT_HOOK_DECAL
		},
		hooks
	);
}

osg::Program* Atlas::createSubdividedProgram(HookList hooks) const {
	// Same SHADER_VERT/SHADER_TYPES as createDefaultProgram() - just one #define ahead of it, so
	// main() reads axisX/axisY from a_axisX/a_axisY (per-vertex) instead of ld.axisX/ld.axisY
	// (per-layer). One source of truth for the shader body either way; see the
	// OSGSLUG_AXIS_PER_VERTEX guards in SHADER_VERT.
	return createProgram(
		{
			.vertMain = SHADER_VERT,
			.types = "#define OSGSLUG_AXIS_PER_VERTEX\n" + SHADER_TYPES,
			.fragMain = SHADER_FRAG
		},
		hooks
	);
}

}
