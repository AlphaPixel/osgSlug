#pragma once

#include "osgSlug/Drawable.hpp"

#include "slughorn/canvas.hpp"

#include <limits>
#include <optional>

namespace osgSlug {

enum class PathMode {
	Miter, // mitered quads + analytical fwidth SDF (fast, no atlas needed)
	Sluggit, // mitered quads + Slug SDF pipeline against a built-in unit square or setShapeKey()'s shape
	Stamp // one shape per point, rotated by points[i].z, Slug SDF pipeline (setShapeKey/setShapeKeys)
};

// PathDrawable - instanced per-segment quad stroke renderer driven by an SSBO of path points.
//
// Typical usage:
// 1. Call atlas->build() then atlas->packTextures().
// 2. For Stamp: define a shape in the atlas and call setShapeKey() before compile(). Stamp mode
//    alone also accepts setShapeKeys() for a per-point shape table - see its comment. Sluggit
//    needs no shape (see setShapeKey()).
// 3. Call setPoints() then add under atlas via atlas->addChild() (triggers compile).
class PathDrawable: public Drawable {
public:
	PathDrawable(PathMode mode = PathMode::Sluggit);

	// setMode() triggers recompile. Other setters take effect on the next compile() call,
	// except setHalfWidth(), setColor(), setJoin(), setMiterLimit(), setCap(), setEffectId(),
	// setEffectParam(), setRevealCount() and setPoints(), which are dynamic.
	void setMode(PathMode mode);

	// Dynamic: the uniform is updated live once compiled and the bound is dirtied, no recompile
	// needed.
	void setHalfWidth(slug_t w);
	slug_t getHalfWidth() const { return _halfWidth; }
	// The shape every instance renders. Stamp requires one. Sluggit samples it across the stroke's
	// width (em-Y fitted to 2 * halfWidth, em-X at the shape's midpoint except at caps and join
	// pieces); with none set (the default Key()), Sluggit renders a built-in unit square in closed
	// form, with no atlas shape or curve/band texture fetches. Takes effect on the next compile().
	void setShapeKey(const slughorn::Key& key) { _shapeKey = key; }

	// Stamp mode only: an indexed table of shapes instead of one fixed shape. points[i].w
	// becomes a 0-based index into `keys`, so each instance can stamp a different shape - e.g.
	// a random ASCII glyph per particle in a text-particle demo, or a mix of icon shapes along a
	// route. Overrides setShapeKey() for Stamp; each key's em-space bounds are looked up once
	// here (atlas->getShape()) and uploaded to a private SSBO (the osgSlug::path.shapes slot),
	// since AtlasShapeData has no room for per-shape em bounds. Triggers recompile, same as
	// setShapeKey().
	void setShapeKeys(std::vector<slughorn::Key> keys);

	// Sluggit mode only. Dynamic: the uniform is updated live once compiled, no recompile needed.
	void setColor(const Vec4& c);
	const Vec4& getColor() const { return _color; }

	// Sluggit mode only: how a subpath's interior points are joined, with the same meaning as
	// slughorn::canvas stroking - a Miter join whose miter ratio exceeds the miter limit is
	// beveled. Dynamic: the uniforms are updated live once compiled (and the bound dirtied for the
	// miter limit), no recompile needed.
	void setJoin(slughorn::canvas::LineJoin join);
	slughorn::canvas::LineJoin getJoin() const { return _join; }
	void setMiterLimit(slug_t limit);
	slug_t getMiterLimit() const { return _miterLimit; }

	// Sluggit mode only: how each subpath's two open ends are capped, with the same meaning as
	// slughorn::canvas stroking. Dynamic: the uniform is updated live once compiled.
	void setCap(slughorn::canvas::LineCap cap);
	slughorn::canvas::LineCap getCap() const { return _cap; }

	// Sluggit mode only: draws the stroke through an Atlas pattern (slughorn::Atlas::addPattern()'s
	// 1-based id; 0 = none), in color. The pattern lives in stroke space - x is arc length along
	// the path, y is across it - with the tile cell's height fitted to the stroke's width, then
	// the pattern's PatternInfo::transform (or setPatternTransform()'s) applied in tile space.
	// Arc length is points[].z at each point plus the distance along its segment, so z must hold
	// each point's cumulative arc length (world units, like xy) for the pattern to run on across
	// joints. Triggers recompile.
	void setPatternId(uint32_t id);
	uint32_t getPatternId() const { return _patternId; }

	// Dynamic: replaces the pattern's tile-space transform (initially its PatternInfo::transform),
	// e.g. a translation to scroll the pattern along the path. No recompile needed.
	void setPatternTransform(const slughorn::Matrix& transform);

	// The osgSlug_VertexHookData.effectId / .effectParam a linked vertex hook reads - the same two
	// fields ShapeDrawable feeds per-layer via setLayerEffectId()/setLayerEffectParam(), so a hook
	// written against one drawable reads them identically here. PathDrawable has no per-layer
	// SSBO, so these are one value shared by every instance; per-instance variety comes from
	// gl_InstanceID, which a hook can read directly.
	//
	// Dynamic: the uniform is updated live once compiled, no recompile needed.
	void setEffectId(int id);
	void setEffectParam(slug_t param);

	// Recompiles, since compile() is what links the hook units. See Drawable::setHooks().
	void setHooks(Atlas::HookList hooks) override;

	// Dynamic: updates the DrawArrays instance count immediately (no recompile needed). The count
	// is clamped to the instances the points provide (one per segment, or one per point for
	// Stamp), so the default reveals everything and keeps doing so as setPoints() grows the path;
	// 0 draws nothing.
	void setRevealCount(size_t n);

	// Dynamic: replaces point data and rebuilds the SSBO binding. xy = position.
	// If called before compile(), the data is staged. If called after, the SSBO is updated live.
	void setPoints(std::vector<Vec4> pts);

	// Multi-subpath variant: concatenates N independent, disconnected point sequences into one
	// SSBO, tagging each point's w component with its subpath index. The Miter/Sluggit shader
	// checks that tag before treating a neighboring point as a real miter neighbor or a real
	// segment - a boundary between two subpaths degenerates to a zero-area quad instead of
	// drawing a spurious connecting segment or computing a nonsense cross-subpath miter. Lets
	// one PathDrawable render many independent paths (e.g. a tile's worth of roads) in one
	// instanced draw call instead of one PathDrawable per path. Incoming w components (if any)
	// are discarded; z is preserved (Stamp mode's per-point rotation, though Stamp doesn't use
	// this method's boundary logic - see computeQuad() in the .cpp).
	//
	// closed[i] (missing entries are false) makes subpath i a closed loop (Miter/Sluggit): its last
	// point joins its first with the current join style, and neither end is capped. Its last
	// point should repeat its first, as slughorn's Path::polylines() returns it; one is appended
	// if it doesn't. Each closed subpath adds two points to the SSBO, which draw nothing.
	void setPaths(const std::vector<std::vector<Vec4>>& subpaths, const std::vector<bool>& closed={});

	// One subpath per polyline, in the form slughorn::canvas::Path::polylines() returns: xy =
	// position, z = the sample's arcLength, closed as the polyline reports.
	void setPaths(const std::vector<slughorn::canvas::Path::Polyline>& polylines);

	// The shape `layer` names in `atlas` (e.g. a Canvas::defineGeometry() Layer), flattened to
	// points at most `step` world units apart and placed where ShapeDrawable would draw the layer's
	// fill (Shape::computeQuad()); arc length is in world units. layer.transform.z, color and the
	// other Layer fields are not used: color, width, join and cap stay this drawable's own.
	void setPaths(const slughorn::Atlas& atlas, const slughorn::Layer& layer, slug_t step);

	void compile() override;
	void drawImplementation(osg::RenderInfo& renderInfo) const override;
	osg::BoundingBox computeBoundingBox() const override;

private:
	// The DrawArrays instance count: _revealCount clamped to what the points provide.
	GLsizei _instanceCount() const;

	// Writes u_patternMeta/u_patternTransform for the current pattern (zero for none).
	void _updatePatternUniforms();

	PathMode _mode = PathMode::Sluggit;
	slug_t _halfWidth = 0.45_cv;
	size_t _revealCount = std::numeric_limits<size_t>::max();
	int _effectId = 0;
	slug_t _effectParam = 0.0_cv;
	Vec4 _color = {1.0f, 1.0f, 1.0f, 1.0f};
	slughorn::canvas::LineJoin _join = slughorn::canvas::LineJoin::Miter;
	slughorn::canvas::LineCap _cap = slughorn::canvas::LineCap::Butt;
	slug_t _miterLimit = 4.0_cv;
	slughorn::Key _shapeKey;
	std::vector<slughorn::Key> _shapeKeys; // Stamp mode multi-shape path; see setShapeKeys()
	uint32_t _patternId = 0;
	std::optional<slughorn::Matrix> _patternTransform;

	osg::ref_ptr<osgx::Vec4Array> _points;
	osg::ref_ptr<osg::ShaderStorageBufferBinding> _ssboBinding;
	osg::ref_ptr<osg::ShaderStorageBufferBinding> _shapeTableBinding;
	osg::ref_ptr<osg::DrawArrays> _drawArrays;
};

}
