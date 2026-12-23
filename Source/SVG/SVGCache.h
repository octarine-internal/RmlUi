#pragma once

#include "../../Include/RmlUi/Core/Types.h"

namespace Rml {

class Element;
class Geometry;

namespace SVG {

	struct SVGDocument;
	struct SVGKey;
	struct SVGTexture;

	struct SVGData : NonCopyMoveable {
		SVGData(SVGDocument& document, SVGTexture& texture, Geometry& geometry, const SVGKey& cache_key);
		~SVGData();

		/// Retrieves the size of the SVG, or the size it had last time while it is still being loaded.
		/// @param[out] dimensions The intrinsic dimensions, zero if they are not known yet.
		/// @return True once the SVG has been loaded.
		bool GetIntrinsicDimensions(Vector2f& dimensions) const;

		/// Renders the SVG. While its texture is still being generated, another size of the same SVG is stretched to fit if there is one.
		/// @param[in] translation The position to render at.
		/// @return False if there is nothing to render yet.
		bool Render(Vector2f translation) const;

		/// Returns true if the SVG can be rendered at its own size.
		bool IsReady() const;

		SVGDocument& document;
		SVGTexture& texture;
		Geometry& geometry;
		const SVGKey& cache_key;
	};

	/// Documents are read, parsed, and rasterized by tasks submitted to the system interface, see SystemInterface::RunTask().
	class SVGCache {
	public:
		enum SourceType {
			File = 1, /// The source is a file path.
			Data = 2  /// The source is raw SVG data.
		};
		static void Initialize();
		static void Shutdown();

		/// Releases textures that have not been used for a while.
		static void Update();
		/// Releases all textures that are not in use.
		static void ReleaseUnused();

		/// Returns a handle to SVG data matching the parameters - creates new data if none is found.
		/// @param[in] source SVG source data or Path to a file containing the SVG source data (type specified by source_type).
		/// @param[in] source_type If source refers to a file or is the SVG source data itself.
		/// @param[in] element Element for which to calculate the dimensions and color.
		/// @param[in] crop_to_content Crop the rendered SVG to its contents.
		/// @param[in] area The area of the element used to determine the SVG dimensions.
		/// @return A handle to the SVG data, with automatic reference counting. Empty if the SVG is known to be invalid.
		///	@note When changing color or dimensions of an SVG without changing the source file, it's best to get a
		/// new handle before releasing the old one, to avoid unnecessarily reloading data.
		static SharedPtr<SVGData> GetHandle(const String& source, SourceType source_type, Element* element, const bool crop_to_content,
			const BoxArea area);
	};

} // namespace SVG
} // namespace Rml
