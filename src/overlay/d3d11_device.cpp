#include "overlay/d3d11_device.hpp"

#include "common.hpp"

namespace cbr::overlay
{
	void com_device_deleter::operator()(ID3D11Device* device) const
	{
		if (device)
		{
			device->Release();
		}
	}

	device_ptr create_d3d11_device()
	{
		ID3D11Device* device             = nullptr;
		UINT flags                       = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
		const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		for (const D3D_FEATURE_LEVEL level : levels)
		{
			if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, &level, 1, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
			{
				return device_ptr(device);
			}
		}
		for (const D3D_FEATURE_LEVEL level : levels)
		{
			if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, &level, 1, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
			{
				return device_ptr(device);
			}
		}
		return device_ptr(nullptr);
	}
} // namespace cbr::overlay
