#include "SVGCache.h"
#include "../../Include/RmlUi/Core/CallbackTexture.h"
#include "../../Include/RmlUi/Core/ComputedValues.h"
#include "../../Include/RmlUi/Core/Core.h"
#include "../../Include/RmlUi/Core/Element.h"
#include "../../Include/RmlUi/Core/ElementDocument.h"
#include "../../Include/RmlUi/Core/FileInterface.h"
#include "../../Include/RmlUi/Core/Geometry.h"
#include "../../Include/RmlUi/Core/Log.h"
#include "../../Include/RmlUi/Core/MeshUtilities.h"
#include "../../Include/RmlUi/Core/RenderManager.h"
#include "../../Include/RmlUi/Core/SystemInterface.h"
#include "../../Include/RmlUi/Core/Texture.h"
#include "../../Include/RmlUi/Core/Utilities.h"
#include "../Core/ControlledLifetimeResource.h"
#include <algorithm>
#include <atomic>
#include <limits>
#include <lunasvg.h>

#ifdef RMLUI_SVG_DEBUG
	#define RMLUI_SVG_DEBUG_LOG(...) Rml::Log::Message(Rml::Log::LT_DEBUG, __VA_ARGS__)
#else
	#define RMLUI_SVG_DEBUG_LOG(...)
#endif

namespace Rml {
namespace SVG {
	struct SVGKey {
		String source_id;
		Vector2i dimensions;
		bool crop_to_content;
		ColourbPremultiplied colour;

		friend bool operator==(const SVGKey& lhs, const SVGKey& rhs)
		{
			return lhs.source_id == rhs.source_id && lhs.dimensions == rhs.dimensions && lhs.crop_to_content == rhs.crop_to_content &&
				lhs.colour == rhs.colour;
		}
	};
} // namespace SVG
} // namespace Rml

namespace std {
template <>
struct hash<::Rml::SVG::SVGKey> {
	size_t operator()(const ::Rml::SVG::SVGKey& key) const noexcept
	{
		size_t hash = 0;
		Rml::Utilities::HashCombine(hash, key.source_id);
		Rml::Utilities::HashCombine(hash, key.dimensions.x);
		Rml::Utilities::HashCombine(hash, key.dimensions.y);
		Rml::Utilities::HashCombine(hash, key.crop_to_content);
		static_assert(sizeof(uint32_t) == sizeof(key.colour), "Expecting color to be 4 bytes");
		Rml::Utilities::HashCombine(hash, *reinterpret_cast<const uint32_t*>(&key.colour[0]));
		return hash;
	}
};
} // namespace std

namespace Rml {
namespace SVG {

	// Textures without any users are kept for this long, so that an icon which is resized, or hidden and shown again, does not disappear meanwhile.
	static constexpr double idle_texture_time = 10.0;

	/// An SVG document as read and parsed by a task. The results belong to the task until it is done.
	struct SVGSource {
		String source;
		SVGCache::SourceType type;
		FileInterface* file_interface;

		bool file_loaded = true;
		UniquePtr<lunasvg::Document> document;
		lunasvg::Box content_box;
		Vector2f dimensions;
		std::atomic<bool> done{false};
	};

	/// A document rasterized by a task. The bitmap belongs to the task until it is done.
	struct SVGBitmap {
		SharedPtr<const SVGSource> source;
		Vector2i dimensions;
		bool crop_to_content;

		lunasvg::Bitmap bitmap;
		std::atomic<bool> done{false};
	};

	struct SVGGeometry {
		ColourbPremultiplied colour;
		UniquePtr<Geometry> geometry;
	};

	struct SVGTexture {
		Vector2i dimensions;
		bool crop_to_content;
		CallbackTexture texture;
		SharedPtr<SVGBitmap> bitmap; // Set while the texture is being generated.
		bool generated = false;
		bool failed = false;
		double idle_since = 0;
		// List of geometries using this texture, one entry for each unique color.
		Vector<SVGGeometry> geometries;
	};

	struct SVGDimensions {
		Vector2f document;
		Vector2f content;
	};

	struct SVGDocument {
		String source_id;
		SharedPtr<SVGSource> source;
		bool loaded = false;
		// List of textures using this document, one entry for each unique render dimension plus meta-data.
		Vector<UniquePtr<SVGTexture>> textures;
	};

	struct SVGCacheData {
		// A list of SVG documents mapped by their path or data. Owns all geometry and textures needed for rendering.
		UnorderedMap<String, UniquePtr<SVGDocument>> documents;

		// Handles are reference-counted lookup keys and views into the SVG document resources. Handles are responsible
		// for cleaning up the resources in the documents, when nothing refers to them any longer. When a handle is
		// destroyed, it also removes itself from the handle map.
		StableUnorderedMap<SVGKey, WeakPtr<SVGData>> handles;

		// The dimensions of every file loaded so far, for laying out elements while the file is being loaded again.
		UnorderedMap<String, SVGDimensions> known_dimensions;

		double next_release_time = std::numeric_limits<double>::infinity();
	};

	static ControlledLifetimeResource<SVGCacheData> svg_cache_data;

	// Task: reads and parses the document.
	static void LoadSource(SVGSource& target)
	{
		String file_data;
		if (target.type == SVGCache::File)
			target.file_loaded = target.file_interface->LoadFile(target.source, file_data);

		const String& data = (target.type == SVGCache::File ? file_data : target.source);

		// We use a reset-release approach here in case clients use a non-std unique_ptr (lunasvg uses std::unique_ptr). We also use
		// loadFromData(char*, size_t) instead of loadFromData(std::string) in case clients use a non-std string.
		if (target.file_loaded)
			target.document.reset(lunasvg::Document::loadFromData(data.data(), data.size()).release());

		if (target.document)
		{
			target.dimensions.x = Math::Max(float(target.document->width()), 1.0f);
			target.dimensions.y = Math::Max(float(target.document->height()), 1.0f);
			target.content_box = target.document->boundingBox();
		}
	}

	// Task: rasterizes the document.
	static void RenderBitmap(SVGBitmap& target)
	{
		lunasvg::Document* document = target.source->document.get();
		if (!document)
			return;

		const Vector2i dimensions = target.dimensions;
		if (target.crop_to_content)
		{
			const lunasvg::Box& smallest_fit = target.source->content_box;

			lunasvg::Matrix matrix(dimensions.x / document->width(), 0, 0, dimensions.y / document->height(), 0, 0);
			matrix.scale(document->width() / smallest_fit.w, document->height() / smallest_fit.h);
			matrix.translate(-smallest_fit.x, -smallest_fit.y);

			target.bitmap = lunasvg::Bitmap(dimensions.x, dimensions.y);
			target.bitmap.clear(0x00000000);
			document->render(target.bitmap, matrix);
		}
		else
		{
			target.bitmap = document->renderToBitmap(dimensions.x, dimensions.y);
		}

		if (!target.bitmap.valid() || !target.bitmap.data())
			return;

		// Swap red and blue channels, assuming LunaSVG v2.3.2 or newer, to convert to RmlUi's expected RGBA-ordering.
		const size_t bitmap_byte_size = target.bitmap.width() * target.bitmap.height() * 4;
		uint8_t* bitmap_data = target.bitmap.data();
		for (size_t i = 0; i < bitmap_byte_size; i += 4)
			std::swap(bitmap_data[i], bitmap_data[i + 2]);
	}

	// Submits a task working on the target, which is skipped if the target is released before its turn.
	template <typename T>
	static void QueueTask(const SharedPtr<T>& target, void (*work)(T&))
	{
		GetSystemInterface()->RunTask([weak = WeakPtr<T>(target), work] {
			if (const SharedPtr<T> locked = weak.lock())
			{
				work(*locked);
				locked->done.store(true, std::memory_order_release);
			}
		});
	}

	static const char* GetName(const SVGSource& source)
	{
		return source.type == SVGCache::File ? source.source.c_str() : "<data>";
	}

	// Returns true once the document is loaded. The first time, it also stores its dimensions and reports any errors.
	static bool IsLoaded(SVGDocument& document)
	{
		const SVGSource& source = *document.source;
		if (document.loaded || !source.done.load(std::memory_order_acquire))
			return document.loaded;

		document.loaded = true;
		if (!source.file_loaded)
			Log::Message(Log::LT_WARNING, "Could not load SVG file %s", source.source.c_str());
		else if (!source.document)
			Log::Message(Log::LT_WARNING, "Could not load SVG data for item %s", GetName(source));
		else if (source.type == SVGCache::File)
			svg_cache_data->known_dimensions[document.source_id] = {source.dimensions, Vector2f(source.content_box.w, source.content_box.h)};

		return true;
	}

	// Callback for generating a texture, called every time the texture is needed until it is submitted or has failed.
	static bool GenerateTexture(const SharedPtr<SVGSource>& source, SVGTexture& texture, const CallbackTextureInterface& texture_interface)
	{
		texture.generated = false;
		texture.failed = true;
		if (texture.dimensions.x == 0 || texture.dimensions.y == 0)
			return false;

		if (!texture.bitmap)
		{
			RMLUI_SVG_DEBUG_LOG("Generating texture: %s, (%d, %d), %s", GetName(*source), texture.dimensions.x, texture.dimensions.y,
				texture.crop_to_content ? "crop_to_content" : "crop_none");
			texture.bitmap = MakeShared<SVGBitmap>();
			texture.bitmap->source = source;
			texture.bitmap->dimensions = texture.dimensions;
			texture.bitmap->crop_to_content = texture.crop_to_content;
			QueueTask(texture.bitmap, &RenderBitmap);
		}

		if (!texture.bitmap->done.load(std::memory_order_acquire))
		{
			texture.failed = false;
			return true;
		}

		const SharedPtr<SVGBitmap> result = std::move(texture.bitmap);
		texture.bitmap.reset();
		if (!source->document)
			return false;

		lunasvg::Bitmap& bitmap = result->bitmap;
		if (!bitmap.valid() || !bitmap.data())
		{
			Log::Message(Log::LT_WARNING, "Could not render SVG to bitmap: %s", GetName(*source));
			return false;
		}

		if (!texture_interface.GenerateTexture(
				{reinterpret_cast<const Rml::byte*>(bitmap.data()), size_t(bitmap.width()) * size_t(bitmap.height()) * 4},
				Vector2i{bitmap.width(), bitmap.height()}))
		{
			Log::Message(Log::LT_WARNING, "Could not generate texture for SVG: %s", GetName(*source));
			return false;
		}

		texture.generated = true;
		texture.failed = false;
		return true;
	}

	// Returns true if the texture can be rendered, otherwise starts generating it.
	static bool IsTextureReady(const SVGTexture& texture)
	{
		return Texture(texture.texture).GetDimensions().x != 0;
	}

	// Finds the ready texture closest in size, to be rendered in place of the given one.
	static const SVGTexture* FindSubstitute(const SVGDocument& document, const SVGTexture& texture)
	{
		const SVGTexture* result = nullptr;
		int smallest_difference = 0;
		for (const UniquePtr<SVGTexture>& candidate : document.textures)
		{
			if (!candidate->generated || candidate->crop_to_content != texture.crop_to_content || !IsTextureReady(*candidate))
				continue;
			const Vector2i delta = candidate->dimensions - texture.dimensions;
			const int difference = Math::Absolute(delta.x) + Math::Absolute(delta.y);
			if (!result || difference < smallest_difference)
			{
				result = candidate.get();
				smallest_difference = difference;
			}
		}
		return result;
	}

	static SVGTexture* FindSVGTexture(SVGDocument& document, Vector2i dimensions, bool crop_to_content)
	{
		auto it = std::find_if(document.textures.begin(), document.textures.end(),
			[&](const auto& entry) { return entry->dimensions == dimensions && entry->crop_to_content == crop_to_content; });
		return it != document.textures.end() ? it->get() : nullptr;
	}

	static Vector<SVGGeometry>::iterator FindSVGGeometry(SVGTexture& texture, const ColourbPremultiplied colour)
	{
		return std::find_if(texture.geometries.begin(), texture.geometries.end(), [&](const SVGGeometry& data) { return data.colour == colour; });
	}

	// Releases all unused textures matching the predicate.
	template <typename Predicate>
	static void ReleaseIdleTextures(SVGDocument& document, Predicate&& predicate)
	{
		auto& textures = document.textures;
		textures.erase(std::remove_if(textures.begin(), textures.end(),
						   [&](const UniquePtr<SVGTexture>& entry) { return entry->geometries.empty() && predicate(*entry); }),
			textures.end());
	}

	template <typename Predicate>
	static void ReleaseIdleTextures(Predicate&& predicate)
	{
		auto& documents = svg_cache_data->documents;
		for (auto it = documents.begin(); it != documents.end();)
		{
			ReleaseIdleTextures(*it->second, predicate);
			if (it->second->textures.empty())
				it = documents.erase(it);
			else
				++it;
		}
	}

	static void ReleaseHandle(const SVGData& handle)
	{
		// There are no longer any users of the cache entry uniquely identified by the handle address. Start from the
		// tip (i.e. per-color data) and remove that entry from its parent. Move up the cache ancestry and erase any
		// entries that no longer have any children.
		SVGDocument& document = handle.document;
		SVGTexture& texture = handle.texture;

		auto it_geometry = FindSVGGeometry(texture, handle.cache_key.colour);
		RMLUI_ASSERT(it_geometry != texture.geometries.cend());
		std::iter_swap(it_geometry, std::prev(texture.geometries.end()));
		texture.geometries.pop_back();

		auto& handles = svg_cache_data->handles;
		handles.erase(handles.find(handle.cache_key));

		if (!texture.geometries.empty())
			return;

		// Keep the last texture that can be rendered, there may be nothing else to show until the next one is ready. The contents of an element are
		// not shown again once they have changed.
		const bool in_use =
			std::any_of(document.textures.begin(), document.textures.end(), [](const auto& entry) { return !entry->geometries.empty(); });
		const bool keep_any = (in_use || document.source->type == SVGCache::File);
		const bool keep = keep_any && (texture.bitmap || texture.generated) && IsTextureReady(texture);
		ReleaseIdleTextures(document, [&](const SVGTexture& entry) {
			if (&entry == &texture)
				return !keep;
			return !keep_any || (keep && entry.crop_to_content == texture.crop_to_content);
		});

		if (keep)
		{
			texture.idle_since = GetSystemInterface()->GetElapsedTime();
			svg_cache_data->next_release_time = Math::Min(svg_cache_data->next_release_time, texture.idle_since + idle_texture_time);
		}
		else if (document.textures.empty())
		{
			RMLUI_SVG_DEBUG_LOG("Releasing document");
			svg_cache_data->documents.erase(svg_cache_data->documents.find(document.source_id));
		}
	}

	SVGData::SVGData(SVGDocument& document, SVGTexture& texture, Geometry& geometry, const SVGKey& cache_key) :
		document(document), texture(texture), geometry(geometry), cache_key(cache_key)
	{}

	SVGData::~SVGData()
	{
		ReleaseHandle(*this);
	}

	bool SVGData::GetIntrinsicDimensions(Vector2f& dimensions) const
	{
		const bool loaded = IsLoaded(document);
		if (loaded)
		{
			const lunasvg::Box& content_box = document.source->content_box;
			dimensions = (texture.crop_to_content ? Vector2f(content_box.w, content_box.h) : document.source->dimensions);
			return true;
		}

		const auto it = svg_cache_data->known_dimensions.find(document.source_id);
		if (it != svg_cache_data->known_dimensions.end())
			dimensions = (texture.crop_to_content ? it->second.content : it->second.document);
		else
			dimensions = {};
		return false;
	}

	bool SVGData::Render(Vector2f translation) const
	{
		const bool loaded = IsLoaded(document);
		if (IsTextureReady(texture))
		{
			geometry.Render(translation, texture.texture);
			return true;
		}
		if (texture.failed)
			return loaded;

		if (const SVGTexture* substitute = FindSubstitute(document, texture))
		{
			geometry.Render(translation, substitute->texture);
			return true;
		}
		return false;
	}

	bool SVGData::IsReady() const
	{
		return IsTextureReady(texture);
	}

	static SharedPtr<SVGData> GetHandle(RenderManager& render_manager, const String& source, SVGCache::SourceType source_type,
		const Vector2i dimensions, const bool crop_to_content, const ColourbPremultiplied colour)
	{
		SVGKey key{source, dimensions, crop_to_content, colour};
		auto& documents = svg_cache_data->documents;
		auto& handles = svg_cache_data->handles;

		const auto it_handle = handles.find(key);
		if (it_handle != handles.cend())
		{
			SharedPtr<SVGData> result = it_handle->second.lock();
			RMLUI_ASSERTMSG(result, "Failed to lock handle in SVG cache");
			return result;
		}

		RMLUI_SVG_DEBUG_LOG("Making new handle: %s, (%d, %d), %s, %#x", source.c_str(), dimensions.x, dimensions.y,
			crop_to_content ? "crop_to_content" : "crop_none", *reinterpret_cast<const uint32_t*>(&colour[0]));

		// Find or create a document
		auto it_document = documents.find(source);
		if (it_document == documents.end())
		{
			auto new_document = MakeUnique<SVGDocument>();
			new_document->source_id = source;
			new_document->source = MakeShared<SVGSource>();
			new_document->source->source = source;
			new_document->source->type = source_type;
			new_document->source->file_interface = GetFileInterface();
			QueueTask(new_document->source, &LoadSource);
			it_document = documents.emplace(source, std::move(new_document)).first;
		}

		SVGDocument& document = *it_document->second;
		if (IsLoaded(document) && !document.source->document)
		{
			if (document.textures.empty())
				documents.erase(it_document);
			return {};
		}

		// Find or create texture
		SVGTexture* texture = FindSVGTexture(document, dimensions, crop_to_content);
		if (!texture)
		{
			document.textures.push_back(MakeUnique<SVGTexture>());
			texture = document.textures.back().get();
			texture->dimensions = dimensions;
			texture->crop_to_content = crop_to_content;
			texture->texture = render_manager.MakeCallbackTexture([source = document.source, texture](const CallbackTextureInterface& texture_interface) {
				return GenerateTexture(source, *texture, texture_interface);
			});
		}

		// Construct and insert per-color geometry
		RMLUI_ASSERTMSG(FindSVGGeometry(*texture, colour) == texture->geometries.end(),
			"We found an existing color entry in the SVG document cache, this should have been found as a cache key map entry instead.");
		SVGGeometry colour_data;
		colour_data.colour = colour;
		Mesh mesh;
		MeshUtilities::GenerateQuad(mesh, Vector2f(0), Vector2f(dimensions), colour, Vector2f(0), Vector2f(1));
		colour_data.geometry = MakeUnique<Geometry>(render_manager.MakeGeometry(std::move(mesh)));
		texture->geometries.push_back(std::move(colour_data));

		// Create and insert the handle
		const auto iterator_inserted = handles.emplace(std::move(key), WeakPtr<SVGData>());
		RMLUI_ASSERTMSG(iterator_inserted.second, "Could not insert entry into the SVG cache handle map, duplicate key.");
		const SVGKey& inserted_key = iterator_inserted.first->first;

		auto svg_handle = MakeShared<SVGData>(document, *texture, *texture->geometries.back().geometry, inserted_key);
		iterator_inserted.first->second = svg_handle;

		return svg_handle;
	}

	void SVGCache::Initialize()
	{
		svg_cache_data.Initialize();
	}

	void SVGCache::Shutdown()
	{
		svg_cache_data.Shutdown();
	}

	void SVGCache::Update()
	{
		const double now = GetSystemInterface()->GetElapsedTime();
		if (now < svg_cache_data->next_release_time)
			return;

		double next_release_time = std::numeric_limits<double>::infinity();
		ReleaseIdleTextures([&](const SVGTexture& texture) {
			const double release_time = texture.idle_since + idle_texture_time;
			if (now >= release_time)
				return true;
			next_release_time = Math::Min(next_release_time, release_time);
			return false;
		});
		svg_cache_data->next_release_time = next_release_time;
	}

	void SVGCache::ReleaseUnused()
	{
		ReleaseIdleTextures([](const SVGTexture&) { return true; });
	}

	SharedPtr<SVGData> SVGCache::GetHandle(const String& source, SourceType source_type, Element* element, const bool crop_to_content,
		const BoxArea area)
	{
		RenderManager* render_manager = element->GetRenderManager();
		if (!render_manager)
			return {};

		const ComputedValues& computed = element->GetComputedValues();
		const ColourbPremultiplied colour = computed.image_color().ToPremultiplied(computed.opacity());
		Vector2i dimensions(element->GetBox().GetSize(area).Round());
		if (dimensions.x == 0 || dimensions.y == 0)
			dimensions = {0, 0};

		if (source_type == File)
		{
			String path;
			if (ElementDocument* document = element->GetOwnerDocument())
			{
				const String document_source_url = StringUtilities::Replace(document->GetSourceURL(), '|', ':');
				GetSystemInterface()->JoinPath(path, document_source_url, source);
			}
			return Rml::SVG::GetHandle(*render_manager, path, source_type, dimensions, crop_to_content, colour);
		}

		return Rml::SVG::GetHandle(*render_manager, source, source_type, dimensions, crop_to_content, colour);
	}

} // namespace SVG
} // namespace Rml
