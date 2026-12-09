// OBS video filter: run RetroArch .slangp presets via librashader (D3D11).
#include <obs-module.h>
#include <graphics/graphics.h>
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <string>

#define LIBRA_RUNTIME_D3D11
#include "librashader_ld.h"

using Microsoft::WRL::ComPtr;

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-librashader", "en-US")

static libra_instance_t g_libra;

struct rs_filter {
	obs_source_t *src;
	std::string preset_path;
	bool reload = true;
	bool broken = false;
	libra_shader_preset_t preset = nullptr;
	libra_d3d11_filter_chain_t chain = nullptr;
	gs_texrender_t *in_tr = nullptr, *out_tr = nullptr;
	uint32_t w = 0, h = 0;
	uint64_t frame = 0;
	ComPtr<ID3D11ShaderResourceView> in_srv;
	ComPtr<ID3D11RenderTargetView> out_rtv;
};

// ---- SEH-protected wrappers (no C++ objects with destructors in here) ----

static bool seh_create_chain(rs_filter *f, ID3D11Device *dev, const char *path)
{
	__try {
		blog(LOG_INFO, "[librashader] loading preset: %s", path);
		if (g_libra.preset_create(path, &f->preset) != NULL) {
			blog(LOG_WARNING, "[librashader] preset_create returned an error");
			f->preset = nullptr;
			return false;
		}
		blog(LOG_INFO, "[librashader] preset loaded, creating filter chain");
		if (g_libra.d3d11_filter_chain_create(&f->preset, dev, nullptr, &f->chain) != NULL) {
			blog(LOG_WARNING, "[librashader] filter_chain_create returned an error");
			f->chain = nullptr;
			return false;
		}
		blog(LOG_INFO, "[librashader] filter chain created");
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		blog(LOG_ERROR, "[librashader] CRASH caught while loading preset/creating chain");
		return false;
	}
}

static bool seh_frame(rs_filter *f, ID3D11DeviceContext *ctx, ID3D11ShaderResourceView *srv,
		      ID3D11RenderTargetView *rtv, const libra_viewport_t *vp)
{
	__try {
		if (f->frame == 0)
			blog(LOG_INFO, "[librashader] running first frame");
		libra_error_t err = g_libra.d3d11_filter_chain_frame(&f->chain, ctx, (size_t)f->frame, srv, rtv, vp,
								     nullptr, nullptr);
		f->frame++;
		if (err != NULL) {
			blog(LOG_WARNING, "[librashader] frame returned an error");
			return false;
		}
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		blog(LOG_ERROR, "[librashader] CRASH caught while running frame");
		return false;
	}
}

// --------------------------------------------------------------------------

static void free_chain(rs_filter *f)
{
	if (f->chain)
		g_libra.d3d11_filter_chain_free(&f->chain);
	if (f->preset)
		g_libra.preset_free(&f->preset);
	f->chain = nullptr;
	f->preset = nullptr;
}

static const char *rs_name(void *)
{
	return "RetroArch Shader (librashader)";
}

static void rs_update(void *data, obs_data_t *s)
{
	auto *f = (rs_filter *)data;
	f->preset_path = obs_data_get_string(s, "preset");
	f->reload = true;
	f->broken = false;
}

static obs_properties_t *rs_props(void *)
{
	obs_properties_t *p = obs_properties_create();
	obs_properties_add_path(p, "preset", "Preset (.slangp)", OBS_PATH_FILE, "Slang preset (*.slangp)", nullptr);
	return p;
}

static void *rs_create(obs_data_t *s, obs_source_t *src)
{
	auto *f = new rs_filter();
	f->src = src;
	rs_update(f, s);
	return f;
}

static void rs_destroy(void *data)
{
	auto *f = (rs_filter *)data;
	obs_enter_graphics();
	free_chain(f);
	gs_texrender_destroy(f->in_tr);
	gs_texrender_destroy(f->out_tr);
	obs_leave_graphics();
	delete f;
}

static bool build(rs_filter *f, uint32_t w, uint32_t h)
{
	free_chain(f);
	f->in_srv.Reset();
	f->out_rtv.Reset();
	gs_texrender_destroy(f->in_tr);
	gs_texrender_destroy(f->out_tr);
	f->in_tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	f->out_tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	f->w = w;
	f->h = h;
	f->frame = 0;

	auto *dev = (ID3D11Device *)gs_get_device_obj();
	blog(LOG_INFO, "[librashader] build %ux%u", w, h);

	for (gs_texrender_t *tr : {f->in_tr, f->out_tr}) {
		gs_texrender_reset(tr);
		if (gs_texrender_begin(tr, w, h))
			gs_texrender_end(tr);
	}
	auto *in_tex = (ID3D11Texture2D *)gs_texture_get_obj(gs_texrender_get_texture(f->in_tr));
	auto *out_tex = (ID3D11Texture2D *)gs_texture_get_obj(gs_texrender_get_texture(f->out_tr));
	if (!in_tex || !out_tex) {
		blog(LOG_WARNING, "[librashader] could not get D3D11 textures from OBS");
		return false;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
srv_desc.Texture2D.MipLevels = 1;
D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
D3D11_TEXTURE2D_DESC td = {};
in_tex->GetDesc(&td);
blog(LOG_INFO, "[librashader] input tex %ux%u fmt %d, source %ux%u", td.Width, td.Height, (int)td.Format, w, h);	
HRESULT hr1 = dev->CreateShaderResourceView(in_tex, &srv_desc, f->in_srv.GetAddressOf());
HRESULT hr2 = dev->CreateRenderTargetView(out_tex, &rtv_desc, f->out_rtv.GetAddressOf());
	if (FAILED(hr1) || FAILED(hr2) || !f->in_srv || !f->out_rtv) {
		blog(LOG_WARNING, "[librashader] SRV/RTV creation failed (%08lx, %08lx)", (unsigned long)hr1,
		     (unsigned long)hr2);
		return false;
	}

	if (f->preset_path.empty())
		return false;
	return seh_create_chain(f, dev, f->preset_path.c_str());
}

static void rs_render(void *data, gs_effect_t *)
{
	auto *f = (rs_filter *)data;
	obs_source_t *target = obs_filter_get_target(f->src);
	uint32_t w = obs_source_get_base_width(target);
	uint32_t h = obs_source_get_base_height(target);
	if (!w || !h || f->broken) {
		obs_source_skip_video_filter(f->src);
		return;
	}

	if (f->reload || w != f->w || h != f->h) {
		f->reload = false;
		if (!build(f, w, h)) {
			f->broken = f->preset_path.empty() ? false : true;
			obs_source_skip_video_filter(f->src);
			return;
		}
	}
	if (!f->chain) {
		obs_source_skip_video_filter(f->src);
		return;
	}

	// 1) Render the source into our input texture
	gs_texrender_reset(f->in_tr);
	if (gs_texrender_begin(f->in_tr, w, h)) {
		vec4 clear;
		vec4_zero(&clear);
		gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
		gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
		obs_source_video_render(target);
		gs_texrender_end(f->in_tr);
	}
	auto *in_tex = (ID3D11Texture2D *)gs_texture_get_obj(gs_texrender_get_texture(f->in_tr));
	auto *dev = (ID3D11Device *)gs_get_device_obj();
	f->in_srv.Reset();
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
srv_desc.Texture2D.MipLevels = 1;
dev->CreateShaderResourceView(in_tex, &srv_desc, f->in_srv.GetAddressOf());
	// 2) Run the shader chain
	ComPtr<ID3D11DeviceContext> ctx;
	dev->GetImmediateContext(ctx.GetAddressOf());

	libra_viewport_t vp = {0.0f, 0.0f, w, h};
	if (!seh_frame(f, ctx.Get(), f->in_srv.Get(), f->out_rtv.Get(), &vp)) {
		f->broken = true;
		obs_source_skip_video_filter(f->src);
		return;
	}

	// 3) Draw the result back into OBS
	gs_effect_t *eff = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *img = gs_effect_get_param_by_name(eff, "image");
	gs_effect_set_texture(img, gs_texrender_get_texture(f->out_tr));
	while (gs_effect_loop(eff, "Draw"))
		gs_draw_sprite(nullptr, 0, w, h);
}

static uint32_t rs_w(void *d)
{
	return obs_source_get_base_width(obs_filter_get_target(((rs_filter *)d)->src));
}
static uint32_t rs_h(void *d)
{
	return obs_source_get_base_height(obs_filter_get_target(((rs_filter *)d)->src));
}

static obs_source_info rs_info = {};

bool obs_module_load(void)
{
	const char *mod_path = obs_get_module_binary_path(obs_current_module());
	std::string dll_path = mod_path ? mod_path : "";
	size_t slash = dll_path.find_last_of("/\\");
	dll_path = (slash == std::string::npos ? "" : dll_path.substr(0, slash + 1)) + "librashader.dll";
	if (!LoadLibraryA(dll_path.c_str()))
		blog(LOG_ERROR, "[librashader] LoadLibrary failed (%lu) for %s", GetLastError(), dll_path.c_str());
	g_libra = librashader_load_instance();
	if (!g_libra.instance_loaded) {
		blog(LOG_ERROR, "[librashader] librashader.dll not found next to the plugin");
		return false;
	}
	blog(LOG_INFO, "[librashader] librashader loaded");
	rs_info.id = "librashader_filter";
	rs_info.type = OBS_SOURCE_TYPE_FILTER;
	rs_info.output_flags = OBS_SOURCE_VIDEO;
	rs_info.get_name = rs_name;
	rs_info.create = rs_create;
	rs_info.destroy = rs_destroy;
	rs_info.update = rs_update;
	rs_info.get_properties = rs_props;
	rs_info.video_render = rs_render;
	rs_info.get_width = rs_w;
	rs_info.get_height = rs_h;
	obs_register_source(&rs_info);
	return true;
}
