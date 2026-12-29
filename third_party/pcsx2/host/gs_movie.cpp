// SPDX-License-Identifier: GPL-3.0+
// Movies in the display's resolution. The game copies every picture of a movie into one of its two display buffers and
// then draws over it (fades, menus). Here the same picture in high resolution takes its place as it arrives, so all of
// that, and the subtitles, stays on top of it. The pictures are decoded on the graphics card by a device of the game's
// own (game/dmc1_movie_player.cpp) and shared with this one: nothing passes through normal memory.
#include "gs_movie.h"
#include "gs_kept_state.h"
#include "pcsx2_gs.h"

#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
constexpr float kWidth = 512.0f, kHeight = 448.0f; // of the PS2's picture
constexpr uint32_t kSecondBuffer = 0x1400;

// What each buffer holds. The engine draws a copied picture only when its buffer is shown, and by then the game may have
// sent the next one to the other buffer. Only used on the engine's thread.
void* s_pictures[2] = {};
void*& PictureAt(uint32_t address) { return s_pictures[address == kSecondBuffer]; }
std::atomic<ID3D11Device*> s_device{nullptr};

struct Shared
{
	void* handle;
	ComPtr<ID3D11ShaderResourceView> light, colour;
};

struct Gpu
{
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11Buffer> rect;
	ComPtr<ID3D11SamplerState> sampler;
	ComPtr<ID3D11BlendState> blend;
	ComPtr<ID3D11RasterizerState> raster;
	std::vector<Shared> opened;
	bool tried = false, ready = false;

	bool Create(ID3D11Device* d)
	{
		if (tried)
			return ready;
		tried = true;
		// BT.709, 16..235, as tools/upscale_videos.py writes them.
		constexpr char code[] = R"(
cbuffer Rect : register(b0) { float4 r; float4 uv; };
Texture2D<float> light : register(t0); Texture2D<float2> colour : register(t1); SamplerState s : register(s0);
struct V { float4 p : SV_Position; float2 u : TEXCOORD; };
V vs(uint i : SV_VertexID)
{
	V o; float2 c = float2(i & 1, i >> 1);
	o.u = lerp(uv.xy, uv.zw, c); o.p = float4(lerp(r.xy, r.zw, c), 0, 1); return o;
}
float4 ps(V v) : SV_Target
{
	float y = (light.Sample(s, v.u) * 255 - 16) / 219;
	float2 c = (colour.Sample(s, v.u) * 255 - 128) / 224;
	return float4(saturate(float3(y + 1.5748 * c.y, y - 0.187324 * c.x - 0.468124 * c.y, y + 1.8556 * c.x)), 1);
})";
		ComPtr<ID3DBlob> v, p;
		if (FAILED(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &v, nullptr)) ||
			FAILED(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &p, nullptr)))
			return false;
		const CD3D11_BUFFER_DESC rectDesc(32, D3D11_BIND_CONSTANT_BUFFER);
		const CD3D11_SAMPLER_DESC samplerDesc(D3D11_DEFAULT);
		CD3D11_RASTERIZER_DESC rasterDesc(D3D11_DEFAULT);
		rasterDesc.CullMode = D3D11_CULL_NONE;
		CD3D11_BLEND_DESC blendDesc(D3D11_DEFAULT); // the PS2's own picture has already set the alpha
		blendDesc.RenderTarget[0].RenderTargetWriteMask =
			D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		return ready = SUCCEEDED(d->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) &&
					   SUCCEEDED(d->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps)) &&
					   SUCCEEDED(d->CreateBuffer(&rectDesc, nullptr, &rect)) &&
					   SUCCEEDED(d->CreateSamplerState(&samplerDesc, &sampler)) &&
					   SUCCEEDED(d->CreateRasterizerState(&rasterDesc, &raster)) &&
					   SUCCEEDED(d->CreateBlendState(&blendDesc, &blend));
	}

	const Shared* Open(ID3D11Device* d, void* handle)
	{
		for (const Shared& s : opened)
		{
			if (s.handle == handle)
				return s.light ? &s : nullptr;
		}
		Shared s{handle};
		ComPtr<ID3D11Texture2D> texture;
		const CD3D11_SHADER_RESOURCE_VIEW_DESC light(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8_UNORM, 0, 1);
		const CD3D11_SHADER_RESOURCE_VIEW_DESC colour(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8_UNORM, 0, 1);
		if (FAILED(d->OpenSharedResource(handle, IID_PPV_ARGS(&texture))) ||
			FAILED(d->CreateShaderResourceView(texture.Get(), &colour, &s.colour)) ||
			FAILED(d->CreateShaderResourceView(texture.Get(), &light, &s.light)))
		{
			std::fprintf(stderr, "[gs] a movie picture cannot be used\n");
			s.light = nullptr;
		}
		opened.push_back(s);
		return s.light ? &opened.back() : nullptr;
	}
};
Gpu s_gpu;
} // namespace

void movie::Ready(ID3D11Device* device)
{
	s_device = device;
}

void movie::Close()
{
	s_device = nullptr;
	s_pictures[0] = s_pictures[1] = nullptr;
	s_gpu = {};
}

bool movie::Replaces(uint32_t address, uint32_t bufferWidth)
{
	return bufferWidth == 8 && (address == 0 || address == kSecondBuffer) && PictureAt(address);
}

void movie::Paint(uint32_t address, void* target, int left, int top, int right, int bottom, float scale)
{
	auto* const view = static_cast<ID3D11RenderTargetView*>(target);
	// PS2X_MOVIE_HALF=1 (tests): the right half stays the PS2's own, to see that both are at the same picture.
	static const bool half = std::getenv("PS2X_MOVIE_HALF") != nullptr;
	if (half)
		right = std::min(right, static_cast<int>(kWidth) / 2);
	void* const shared = PictureAt(address);
	if (!view || !shared || right <= left)
		return;
	ComPtr<ID3D11Device> device;
	view->GetDevice(&device);
	ComPtr<ID3D11DeviceContext> plain;
	device->GetImmediateContext(&plain);
	ComPtr<ID3D11DeviceContext1> context;
	if (FAILED(plain.As(&context)) || !s_gpu.Create(device.Get()))
		return;
	const Shared* const picture = s_gpu.Open(device.Get(), shared);
	if (!picture)
		return;
	ComPtr<ID3D11Resource> resource;
	view->GetResource(&resource);
	ComPtr<ID3D11Texture2D> texture;
	resource.As(&texture);
	D3D11_TEXTURE2D_DESC size;
	texture->GetDesc(&size);

	const KeptState kept(context.Get());
	ComPtr<ID3D11RenderTargetView> targetBefore;
	ComPtr<ID3D11DepthStencilView> depthBefore;
	context->OMGetRenderTargets(1, &targetBefore, &depthBefore);
	ComPtr<ID3D11ShaderResourceView> secondBefore;
	context->PSGetShaderResources(1, 1, &secondBefore);

	const float w = static_cast<float>(size.Width), h = static_cast<float>(size.Height);
	const float values[8] = {left * scale * 2.0f / w - 1.0f, 1.0f - top * scale * 2.0f / h, right * scale * 2.0f / w - 1.0f,
		1.0f - bottom * scale * 2.0f / h, left / kWidth, top / kHeight, right / kWidth, bottom / kHeight};
	const CD3D11_VIEWPORT viewport(0.0f, 0.0f, w, h);
	ID3D11ShaderResourceView* const views[2] = {picture->light.Get(), picture->colour.Get()};
	context->UpdateSubresource(s_gpu.rect.Get(), 0, nullptr, values, 0, 0);
	context->OMSetRenderTargets(1, &view, nullptr);
	context->OMSetBlendState(s_gpu.blend.Get(), nullptr, 0xFFFFFFFFu);
	context->OMSetDepthStencilState(nullptr, 0);
	context->RSSetViewports(1, &viewport);
	context->RSSetState(s_gpu.raster.Get());
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	context->GSSetShader(nullptr, nullptr, 0);
	context->VSSetShader(s_gpu.vs.Get(), nullptr, 0);
	context->VSSetConstantBuffers(0, 1, s_gpu.rect.GetAddressOf());
	context->PSSetShader(s_gpu.ps.Get(), nullptr, 0);
	context->PSSetSamplers(0, 1, s_gpu.sampler.GetAddressOf());
	context->PSSetShaderResources(0, 2, views);
	context->Draw(4, 0);
	context->PSSetShaderResources(1, 1, secondBefore.GetAddressOf());
	context->OMSetRenderTargets(1, targetBefore.GetAddressOf(), depthBefore.Get());
}

void pcsx2gs::SetMoviePicture(int buffer, void* shared)
{
	s_pictures[buffer & 1] = shared;
}

void pcsx2gs::ForgetMovie()
{
	s_pictures[0] = s_pictures[1] = nullptr;
	s_gpu.opened.clear();
}

uint64_t pcsx2gs::Adapter()
{
	ComPtr<ID3D11Device> device = s_device.load();
	ComPtr<IDXGIDevice> dxgi;
	ComPtr<IDXGIAdapter> adapter;
	DXGI_ADAPTER_DESC desc;
	if (!device || FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)))
		return 0;
	return static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32 | desc.AdapterLuid.LowPart;
}
