// SPDX-License-Identifier: GPL-3.0+
#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

// What the engine has set, put back when this goes. A separate ID3DDeviceContextState would be shorter, but merely
// creating one makes RivaTuner's overlay disappear.
struct KeptState
{
	ID3D11DeviceContext1* c;
	Microsoft::WRL::ComPtr<ID3D11InputLayout> layout;
	D3D11_PRIMITIVE_TOPOLOGY topology;
	Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
	Microsoft::WRL::ComPtr<ID3D11GeometryShader> gs;
	Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	UINT first = 0, count = 0;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
	Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler;
	Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
	float factor[4];
	UINT mask, reference;
	Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth;
	Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster;
	D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

	explicit KeptState(ID3D11DeviceContext1* context) : c(context)
	{
		c->IAGetInputLayout(&layout);
		c->IAGetPrimitiveTopology(&topology);
		c->VSGetShader(&vs, nullptr, nullptr);
		c->GSGetShader(&gs, nullptr, nullptr);
		c->PSGetShader(&ps, nullptr, nullptr);
		c->VSGetConstantBuffers1(0, 1, &buffer, &first, &count);
		c->PSGetShaderResources(0, 1, &view);
		c->PSGetSamplers(0, 1, &sampler);
		c->OMGetBlendState(&blend, factor, &mask);
		c->OMGetDepthStencilState(&depth, &reference);
		c->RSGetState(&raster);
		c->RSGetViewports(&viewportCount, viewports);
	}
	~KeptState()
	{
		c->IASetInputLayout(layout.Get());
		c->IASetPrimitiveTopology(topology);
		c->VSSetShader(vs.Get(), nullptr, 0);
		c->GSSetShader(gs.Get(), nullptr, 0);
		c->PSSetShader(ps.Get(), nullptr, 0);
		if (buffer && count != 0 && (first != 0 || count < D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT))
			c->VSSetConstantBuffers1(0, 1, buffer.GetAddressOf(), &first, &count);
		else
			c->VSSetConstantBuffers(0, 1, buffer.GetAddressOf());
		c->PSSetShaderResources(0, 1, view.GetAddressOf());
		c->PSSetSamplers(0, 1, sampler.GetAddressOf());
		c->OMSetBlendState(blend.Get(), factor, mask);
		c->OMSetDepthStencilState(depth.Get(), reference);
		c->RSSetState(raster.Get());
		c->RSSetViewports(viewportCount, viewports);
	}
};
