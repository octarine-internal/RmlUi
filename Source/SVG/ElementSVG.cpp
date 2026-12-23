#include "../../Include/RmlUi/SVG/ElementSVG.h"
#include "../../Include/RmlUi/Core/ComputedValues.h"
#include "../../Include/RmlUi/Core/ElementUtilities.h"
#include "../../Include/RmlUi/Core/Geometry.h"
#include "../../Include/RmlUi/Core/PropertyIdSet.h"
#include "../Core/Layout/LayoutDetails.h"
#include "SVGCache.h"

namespace Rml {

RMLUI_RTTI_Define(ElementSVG)

ElementSVG::ElementSVG(const String& tag) : Element(tag) {}
ElementSVG::~ElementSVG()
{
	handle.reset();
	previous_handle.reset();
}

bool ElementSVG::GetIntrinsicDimensions(Vector2f& dimensions, float& ratio)
{
	EnsureSourceLoaded();

	const bool has_width = HasAttribute("width");
	const bool has_height = HasAttribute("height");

	dimensions = Vector2f(0);
	awaiting_dimensions = false;
	if (handle && !handle->GetIntrinsicDimensions(dimensions))
	{
		if (dimensions == Vector2f(0) && previous_handle)
			previous_handle->GetIntrinsicDimensions(dimensions);
		awaiting_dimensions = !(has_width && has_height);
		if (awaiting_dimensions)
			RequestUpdate();
	}

	if (has_width)
	{
		dimensions.x = GetAttribute<float>("width", 0);
	}
	if (has_height)
	{
		dimensions.y = GetAttribute<float>("height", 0);
	}

	if (dimensions.y > 0)
		ratio = dimensions.x / dimensions.y;

	dimensions *= ElementUtilities::GetDensityIndependentPixelRatio(this);

	return true;
}

void ElementSVG::OnUpdate()
{
	Vector2f dimensions;
	if (awaiting_dimensions && (!handle || handle->GetIntrinsicDimensions(dimensions)))
	{
		awaiting_dimensions = false;
		if (!LayoutDetails::HasFixedSize(GetComputedValues()))
			DirtyLayout();
	}
}

bool ElementSVG::UpdatesEveryFrame() const
{
	return awaiting_dimensions;
}

void ElementSVG::OnRender()
{
	EnsureSourceLoaded();

	const Vector2f offset = GetAbsoluteOffset(BoxArea::Content);
	if (!handle || handle->Render(offset))
		previous_handle.reset();
	else if (previous_handle)
		previous_handle->Render(offset);
}

void ElementSVG::OnResize()
{
	svg_dirty = true;
}

void ElementSVG::OnAttributeChange(const ElementAttributes& changed_attributes)
{
	Element::OnAttributeChange(changed_attributes);

	if (changed_attributes.count("src") || changed_attributes.count("crop-to-content"))
	{
		svg_dirty = true;
		DirtyLayout();
	}

	if (changed_attributes.find("width") != changed_attributes.end() || changed_attributes.find("height") != changed_attributes.end())
	{
		DirtyLayout();
	}
}

void ElementSVG::OnPropertyChange(const PropertyIdSet& changed_properties)
{
	Element::OnPropertyChange(changed_properties);

	if (changed_properties.Contains(PropertyId::ImageColor) || changed_properties.Contains(PropertyId::Opacity))
	{
		svg_dirty = true;
	}
}

void ElementSVG::GetInnerRML(String& content) const
{
	// If the SVG is from a file source don't add anything to the content string.
	const auto source = GetAttribute<String>("src", "");
	if (!source.empty())
		return;

	content += svg_data;
}

void ElementSVG::SetInnerRML(const String& content)
{
	// If the SVG is from a file source don't set the svg xml data on the element.
	const auto source = GetAttribute<String>("src", "");
	if (!source.empty())
		return;

	svg_data = content;
	svg_dirty = true;
	EnsureSourceLoaded();
}

void ElementSVG::EnsureSourceLoaded()
{
	if (!svg_dirty)
		return;

	svg_dirty = false;

	if (handle && handle->IsReady())
		previous_handle = std::move(handle);

	const bool crop_to_content = HasAttribute("crop-to-content");
	const auto source = GetAttribute<String>("src", "");
	if (source.empty())
	{
		// Build an svg wrapper tag, copying all but src attribute (expected attributes could be width, height, viewBox, etc.)
		String svg_element_source = "<svg ";
		ElementAttributes attrs = GetAttributes();
		for (auto& attr : attrs)
		{
			if (attr.first == "src")
				continue;
			svg_element_source.append(attr.first);
			svg_element_source.append("=\"");
			svg_element_source.append(StringUtilities::EncodeRml(attr.second.Get<String>()));
			svg_element_source.append("\" ");
		}
		svg_element_source.append(">");
		svg_element_source.append(svg_data);
		svg_element_source.append("</svg>");

		handle = SVG::SVGCache::GetHandle(svg_element_source, SVG::SVGCache::Data, this, crop_to_content, BoxArea::Content);
	}
	else
	{
		handle = SVG::SVGCache::GetHandle(source, SVG::SVGCache::File, this, crop_to_content, BoxArea::Content);
	}
}
} // namespace Rml
