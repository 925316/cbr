#pragma once

#include <d3d11.h>
#include <memory>

namespace cbr::overlay
{
	struct com_device_deleter
	{
		void operator()(ID3D11Device* device) const;
	};

	using device_ptr = std::unique_ptr<ID3D11Device, com_device_deleter>;

	// Hardware D3D11 device with a WARP software fallback; returns null when
	// both fail.
	device_ptr create_d3d11_device();
} // namespace cbr::overlay
