// OBS video filter: run RetroArch .slangp presets via librashader (D3D11).
#include <obs-module.h>
#include <graphics/graphics.h>
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <string>
#include <map>
#include <vector>
#include <mutex>
#include <cstring>
#include <cctype>
#include <util/platform.h>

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
	uint32_t in_w = 0, in_h = 0; // size fed to the shader (after pixel-size downscale)
	float pixel = 1.0f;
	float aspect = 0.0f; // 0 = keep source aspect
	uint32_t out_w = 0, out_h = 0; // filter output size
	uint64_t frame = 0;
	ComPtr<ID3D11ShaderResourceView> in_srv;
	ComPtr<ID3D11RenderTargetView> out_rtv;

	// Preset parameters (sliders)
	std::mutex mtx;
	std::map<std::string, float> params; // name -> value
	bool params_dirty = false;
	std::vector<std::string> prop_keys; // "p_<name>" keys currently shown in the UI
};

// Output size: keep the source height, change the width to match the chosen aspect ratio
static void calc_out(const rs_filter *f, uint32_t w, uint32_t h, uint32_t *ow, uint32_t *oh)
{
	*oh = h;
	*ow = f->aspect > 0.0f ? (uint32_t)(h * f->aspect + 0.5f) : w;
	if (*ow < 1)
		*ow = 1;
}

// ---- Save/restore D3D11 pipeline state around librashader --------------
// OBS caches D3D11 state and doesn't know librashader changed it, so we put
// everything back exactly as we found it.

template<typename T> static void rel(T *&p)
{
	if (p) {
		p->Release();
		p = nullptr;
	}
}

struct d3d_saved_state {
	UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT nsr = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_RECT srs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	ID3D11RasterizerState *rs = nullptr;
	ID3D11BlendState *bs = nullptr;
	FLOAT bf[4] = {};
	UINT sm = 0;
	ID3D11DepthStencilState *dss = nullptr;
	UINT sref = 0;
	ID3D11RenderTargetView *rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView *dsv = nullptr;
	ID3D11InputLayout *il = nullptr;
	D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ID3D11VertexShader *vs = nullptr;
	ID3D11PixelShader *ps = nullptr;
	ID3D11Buffer *vb[4] = {};
	UINT vbs[4] = {}, vbo[4] = {};
	ID3D11Buffer *ib = nullptr;
	DXGI_FORMAT ibf = DXGI_FORMAT_UNKNOWN;
	UINT ibo = 0;
	ID3D11Buffer *vcb[4] = {};
	ID3D11Buffer *pcb[4] = {};
	ID3D11ShaderResourceView *psrv[8] = {};
	ID3D11SamplerState *psam[4] = {};

	void capture(ID3D11DeviceContext *c)
	{
		c->RSGetViewports(&nvp, vps);
		c->RSGetScissorRects(&nsr, srs);
		c->RSGetState(&rs);
		c->OMGetBlendState(&bs, bf, &sm);
		c->OMGetDepthStencilState(&dss, &sref);
		c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
		c->IAGetInputLayout(&il);
		c->IAGetPrimitiveTopology(&topo);
		c->VSGetShader(&vs, nullptr, nullptr);
		c->PSGetShader(&ps, nullptr, nullptr);
		c->IAGetVertexBuffers(0, 4, vb, vbs, vbo);
		c->IAGetIndexBuffer(&ib, &ibf, &ibo);
		c->VSGetConstantBuffers(0, 4, vcb);
		c->PSGetConstantBuffers(0, 4, pcb);
		c->PSGetShaderResources(0, 8, psrv);
		c->PSGetSamplers(0, 4, psam);
	}

	void restore(ID3D11DeviceContext *c)
	{
		// Unbind our output first so nothing is bound as input and output together
		ID3D11ShaderResourceView *null_srv[8] = {};
		c->PSSetShaderResources(0, 8, null_srv);

		c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
		c->RSSetViewports(nvp, vps);
		c->RSSetScissorRects(nsr, srs);
		c->RSSetState(rs);
		c->OMSetBlendState(bs, bf, sm);
		c->OMSetDepthStencilState(dss, sref);
		c->IASetInputLayout(il);
		c->IASetPrimitiveTopology(topo);
		c->VSSetShader(vs, nullptr, 0);
		c->PSSetShader(ps, nullptr, 0);
		c->IASetVertexBuffers(0, 4, vb, vbs, vbo);
		c->IASetIndexBuffer(ib, ibf, ibo);
		c->VSSetConstantBuffers(0, 4, vcb);
		c->PSSetConstantBuffers(0, 4, pcb);
		c->PSSetShaderResources(0, 8, psrv);
		c->PSSetSamplers(0, 4, psam);

		rel(rs);
		rel(bs);
		rel(dss);
		rel(dsv);
		rel(il);
		rel(vs);
		rel(ps);
		rel(ib);
		for (auto &p : rtv) rel(p);
		for (auto &p : vb) rel(p);
		for (auto &p : vcb) rel(p);
		for (auto &p : pcb) rel(p);
		for (auto &p : psrv) rel(p);
		for (auto &p : psam) rel(p);
	}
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

static bool seh_set_param(rs_filter *f, const char *name, float value)
{
	__try {
		return g_libra.d3d11_filter_chain_set_param(&f->chain, name, value) == NULL;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		blog(LOG_ERROR, "[librashader] CRASH caught while setting a parameter");
		return false;
	}
}

// Loads a preset just to read its parameter list. Caller must call seh_free_params.
static bool seh_get_params(const char *path, libra_shader_preset_t *preset, libra_preset_param_list_t *list)
{
	__try {
		if (g_libra.preset_create(path, preset) != NULL) {
			*preset = nullptr;
			return false;
		}
		if (g_libra.preset_get_runtime_params(preset, list) != NULL) {
			g_libra.preset_free(preset);
			*preset = nullptr;
			return false;
		}
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		blog(LOG_ERROR, "[librashader] CRASH caught while reading preset parameters");
		return false;
	}
}

static void seh_free_params(libra_shader_preset_t *preset, libra_preset_param_list_t list)
{
	__try {
		g_libra.preset_free_runtime_params(list);
		g_libra.preset_free(preset);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		blog(LOG_ERROR, "[librashader] CRASH caught while freeing parameters");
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
	std::string np = obs_data_get_string(s, "preset");
	if (np != f->preset_path) {
		f->preset_path = np;
		f->reload = true;
		f->broken = false;
	}

	float px = (float)obs_data_get_double(s, "pixel_scale");
	if (px < 1.0f)
		px = 1.0f;
	if (px != f->pixel) {
		f->pixel = px;
		f->reload = true;
	}

	float ar = (float)obs_data_get_double(s, "aspect_ratio");
	if (ar < 0.0f)
		ar = 0.0f;
	if (ar != f->aspect) {
		f->aspect = ar;
		f->reload = true;
	}

	// Collect slider values: user-set values, plus defaults for sliders on screen
	std::map<std::string, float> m;
	for (obs_data_item_t *it = obs_data_first(s); it; obs_data_item_next(&it)) {
		const char *n = obs_data_item_get_name(it);
		if (n && strncmp(n, "p_", 2) == 0)
			m[n + 2] = (float)obs_data_item_get_double(it);
	}
	std::lock_guard<std::mutex> lk(f->mtx);
	for (const auto &k : f->prop_keys) {
		std::string name = k.substr(2);
		if (m.find(name) == m.end())
			m[name] = (float)obs_data_get_double(s, k.c_str());
	}
	f->params = m;
	f->params_dirty = true;
}

// Add one slider per preset parameter
static void add_param_props(obs_properties_t *props, rs_filter *f, const char *path, obs_data_t *settings)
{
	for (const auto &k : f->prop_keys)
		obs_properties_remove_by_name(props, k.c_str());
	f->prop_keys.clear();
	if (!path || !*path)
		return;

	libra_shader_preset_t preset = nullptr;
	libra_preset_param_list_t list = {};
	if (!seh_get_params(path, &preset, &list))
		return;

	for (uint64_t i = 0; i < list.length; i++) {
		const libra_preset_param_t &p = list.parameters[i];
		if (!p.name || p.maximum <= p.minimum)
			continue;
		std::string key = std::string("p_") + p.name;
		double step = p.step > 0.0f ? p.step : (p.maximum - p.minimum) / 100.0;
		const char *label = (p.description && *p.description) ? p.description : p.name;
		obs_properties_add_float_slider(props, key.c_str(), label, p.minimum, p.maximum, step);
		obs_data_set_default_double(settings, key.c_str(), p.initial);
		f->prop_keys.push_back(key);
	}
	blog(LOG_INFO, "[librashader] %zu parameters found", f->prop_keys.size());
	seh_free_params(&preset, list);
}

static bool preset_modified(void *priv, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	auto *f = (rs_filter *)priv;
	// Forget slider values saved for the previous preset
	std::vector<std::string> stale;
	for (obs_data_item_t *it = obs_data_first(settings); it; obs_data_item_next(&it)) {
		const char *n = obs_data_item_get_name(it);
		if (n && strncmp(n, "p_", 2) == 0)
			stale.push_back(n);
	}
	for (const auto &n : stale)
		obs_data_unset_user_value(settings, n.c_str());
	add_param_props(props, f, obs_data_get_string(settings, "preset"), settings);
	return true;
}

// ---- Saved settings (user presets) ------------------------------------------
// Stored as small JSON files in OBS's plugin_config folder.

static std::string saves_dir()
{
	char *p = obs_module_config_path("presets");
	std::string d = p ? p : "";
	bfree(p);
	return d;
}

static std::string safe_name(const char *n)
{
	std::string r;
	for (; n && *n; n++) {
		unsigned char c = (unsigned char)*n;
		if (c >= 128 || isalnum(c) || c == ' ' || c == '-' || c == '_')
			r += (char)c;
		else
			r += '_';
	}
	size_t a = r.find_first_not_of(' ');
	if (a == std::string::npos)
		return "";
	size_t b = r.find_last_not_of(' ');
	return r.substr(a, b - a + 1);
}

static bool save_clicked(obs_properties_t *, obs_property_t *, void *priv)
{
	auto *f = (rs_filter *)priv;
	obs_data_t *s = obs_source_get_settings(f->src);
	std::string name = safe_name(obs_data_get_string(s, "preset_name"));
	if (name.empty()) {
		blog(LOG_WARNING, "[librashader] type a name before saving");
		obs_data_release(s);
		return false;
	}
	obs_data_t *out = obs_data_create();
	obs_data_set_string(out, "preset", obs_data_get_string(s, "preset"));
	obs_data_set_double(out, "pixel_scale", obs_data_get_double(s, "pixel_scale"));
	obs_data_set_double(out, "aspect_ratio", obs_data_get_double(s, "aspect_ratio"));
	for (const auto &k : f->prop_keys)
		obs_data_set_double(out, k.c_str(), obs_data_get_double(s, k.c_str()));

	std::string dir = saves_dir();
	os_mkdirs(dir.c_str());
	std::string file = dir + "/" + name + ".json";
	bool ok = obs_data_save_json_safe(out, file.c_str(), "tmp", "bak");
	blog(LOG_INFO, "[librashader] save '%s': %s", name.c_str(), ok ? "ok" : "FAILED");
	obs_data_release(out);
	obs_data_release(s);
	return true; // refresh the list
}

static bool load_clicked(obs_properties_t *, obs_property_t *, void *priv)
{
	auto *f = (rs_filter *)priv;
	obs_data_t *s = obs_source_get_settings(f->src);
	std::string name = obs_data_get_string(s, "saved_preset");
	if (name.empty()) {
		obs_data_release(s);
		return false;
	}
	std::string file = saves_dir() + "/" + name + ".json";
	obs_data_t *loaded = obs_data_create_from_json_file(file.c_str());
	if (loaded) {
		// forget slider values from the current preset first
		std::vector<std::string> stale;
		for (obs_data_item_t *it = obs_data_first(s); it; obs_data_item_next(&it)) {
			const char *n = obs_data_item_get_name(it);
			if (n && strncmp(n, "p_", 2) == 0)
				stale.push_back(n);
		}
		for (const auto &n : stale)
			obs_data_unset_user_value(s, n.c_str());
		obs_source_update(f->src, loaded);
		blog(LOG_INFO, "[librashader] loaded '%s'", name.c_str());
		obs_data_release(loaded);
	} else {
		blog(LOG_WARNING, "[librashader] could not read %s", file.c_str());
	}
	obs_data_release(s);
	return true; // rebuild the sliders
}

static bool delete_clicked(obs_properties_t *, obs_property_t *, void *priv)
{
	auto *f = (rs_filter *)priv;
	obs_data_t *s = obs_source_get_settings(f->src);
	std::string name = obs_data_get_string(s, "saved_preset");
	if (!name.empty()) {
		std::string file = saves_dir() + "/" + name + ".json";
		os_unlink(file.c_str());
		obs_data_set_string(s, "saved_preset", "");
		blog(LOG_INFO, "[librashader] deleted '%s'", name.c_str());
	}
	obs_data_release(s);
	return true;
}

static void fill_saved_list(obs_property_t *list)
{
	obs_property_list_add_string(list, "(choose one)", "");
	std::string pat = saves_dir() + "/*.json";
	os_glob_t *g = nullptr;
	if (os_glob(pat.c_str(), 0, &g) != 0 || !g)
		return;
	for (size_t i = 0; i < g->gl_pathc; i++) {
		if (g->gl_pathv[i].directory)
			continue;
		std::string path = g->gl_pathv[i].path;
		size_t slash = path.find_last_of("/\\");
		std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
		if (base.size() > 5)
			base.resize(base.size() - 5); // strip ".json"
		obs_property_list_add_string(list, base.c_str(), base.c_str());
	}
	os_globfree(g);
}

static obs_properties_t *rs_props(void *data)
{
	auto *f = (rs_filter *)data;
	obs_properties_t *p = obs_properties_create();
	obs_property_t *pp = obs_properties_add_path(p, "preset", "Preset (.slangp)", OBS_PATH_FILE,
						     "Slang preset (*.slangp)", nullptr);
	obs_property_t *ps = obs_properties_add_list(p, "pixel_scale", "Pixel size", OBS_COMBO_TYPE_LIST,
						     OBS_COMBO_FORMAT_FLOAT);
	static const struct {
		const char *name;
		double value;
	} sizes[] = {{"x1 (off)", 1.0},
		     {"x2", 2.0},
		     {"x2.25 (480p -> 1080p)", 2.25},
		     {"x3", 3.0},
		     {"x4", 4.0},
		     {"x4.5 (240p -> 1080p)", 4.5},
		     {"x5", 5.0},
		     {"x5.4 (200p -> 1080p)", 5.4},
		     {"x6 (240p -> 1440p)", 6.0},
		     {"x7", 7.0},
		     {"x7.2 (200p -> 1440p)", 7.2},
		     {"x8", 8.0},
		     {"x9 (240p -> 4K)", 9.0},
		     {"x10", 10.0},
		     {"x10.8 (200p -> 4K)", 10.8}};
	for (const auto &e : sizes)
		obs_property_list_add_float(ps, e.name, e.value);

	obs_property_t *ap = obs_properties_add_list(p, "aspect_ratio", "Aspect ratio", OBS_COMBO_TYPE_LIST,
						     OBS_COMBO_FORMAT_FLOAT);
	static const struct {
		const char *name;
		double value;
	} aspects[] = {{"Same as source", 0.0},       {"4:3 (most consoles, CRT TVs)", 4.0 / 3.0},
		       {"5:4", 5.0 / 4.0},            {"3:2 (Game Boy Advance)", 3.0 / 2.0},
		       {"16:10", 16.0 / 10.0},        {"16:9", 16.0 / 9.0},
		       {"21:9", 21.0 / 9.0},          {"8:7 (SNES / NES pixels)", 8.0 / 7.0},
		       {"10:9 (Game Boy)", 10.0 / 9.0}, {"1:1 (square)", 1.0}};
	for (const auto &e : aspects)
		obs_property_list_add_float(ap, e.name, e.value);
	if (f) {
		obs_properties_add_text(p, "preset_name", "Name for this preset", OBS_TEXT_DEFAULT);
		obs_properties_add_button2(p, "save_btn", "Save current settings", save_clicked, f);
		obs_property_t *lp = obs_properties_add_list(p, "saved_preset", "Saved settings", OBS_COMBO_TYPE_LIST,
							     OBS_COMBO_FORMAT_STRING);
		fill_saved_list(lp);
		obs_properties_add_button2(p, "load_btn", "Load selected", load_clicked, f);
		obs_properties_add_button2(p, "delete_btn", "Delete selected", delete_clicked, f);

		obs_property_set_modified_callback2(pp, preset_modified, f);
		obs_data_t *settings = obs_source_get_settings(f->src);
		add_param_props(p, f, f->preset_path.c_str(), settings);
		obs_data_release(settings);
	}
	return p;
}

static void rs_defaults(obs_data_t *s)
{
	obs_data_set_default_double(s, "pixel_scale", 1.0);
	obs_data_set_default_double(s, "aspect_ratio", 0.0);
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

static bool make_srv(ID3D11Device *dev, ID3D11Texture2D *tex, ID3D11ShaderResourceView **out)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
	d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	d.Texture2D.MipLevels = 1;
	return SUCCEEDED(dev->CreateShaderResourceView(tex, &d, out));
}

static void apply_params(rs_filter *f)
{
	std::map<std::string, float> copy;
	{
		std::lock_guard<std::mutex> lk(f->mtx);
		if (!f->params_dirty)
			return;
		copy = f->params;
		f->params_dirty = false;
	}
	for (const auto &kv : copy)
		seh_set_param(f, kv.first.c_str(), kv.second);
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
	calc_out(f, w, h, &f->out_w, &f->out_h);
	f->in_w = (uint32_t)(f->out_w / f->pixel + 0.5f);
	f->in_h = (uint32_t)(f->out_h / f->pixel + 0.5f);
	if (f->in_w < 1)
		f->in_w = 1;
	if (f->in_h < 1)
		f->in_h = 1;
	f->frame = 0;

	auto *dev = (ID3D11Device *)gs_get_device_obj();
	blog(LOG_INFO, "[librashader] build source %ux%u, output %ux%u, shader input %ux%u", w, h, f->out_w, f->out_h,
	     f->in_w, f->in_h);

	gs_texrender_reset(f->in_tr);
	if (gs_texrender_begin(f->in_tr, f->in_w, f->in_h))
		gs_texrender_end(f->in_tr);
	gs_texrender_reset(f->out_tr);
	if (gs_texrender_begin(f->out_tr, f->out_w, f->out_h))
		gs_texrender_end(f->out_tr);
	auto *in_tex = (ID3D11Texture2D *)gs_texture_get_obj(gs_texrender_get_texture(f->in_tr));
	auto *out_tex = (ID3D11Texture2D *)gs_texture_get_obj(gs_texrender_get_texture(f->out_tr));
	if (!in_tex || !out_tex) {
		blog(LOG_WARNING, "[librashader] could not get D3D11 textures from OBS");
		return false;
	}

	D3D11_TEXTURE2D_DESC td = {};
	in_tex->GetDesc(&td);
	blog(LOG_INFO, "[librashader] input tex %ux%u fmt %d, source %ux%u", td.Width, td.Height, (int)td.Format, w, h);

	D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
	rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	HRESULT hr1 = make_srv(dev, in_tex, f->in_srv.GetAddressOf()) ? S_OK : E_FAIL;
	HRESULT hr2 = dev->CreateRenderTargetView(out_tex, &rtv_desc, f->out_rtv.GetAddressOf());
	if (FAILED(hr1) || FAILED(hr2) || !f->in_srv || !f->out_rtv) {
		blog(LOG_WARNING, "[librashader] SRV/RTV creation failed (%08lx, %08lx)", (unsigned long)hr1,
		     (unsigned long)hr2);
		return false;
	}

	if (f->preset_path.empty())
		return false;
	bool ok = seh_create_chain(f, dev, f->preset_path.c_str());
	if (ok) {
		std::lock_guard<std::mutex> lk(f->mtx);
		f->params_dirty = true;
	}
	return ok;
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
	if (gs_texrender_begin(f->in_tr, f->in_w, f->in_h)) {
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
	make_srv(dev, in_tex, f->in_srv.GetAddressOf());

	// 2) Run the shader chain, saving and restoring OBS's D3D11 state around it
	ComPtr<ID3D11DeviceContext> ctx;
	dev->GetImmediateContext(ctx.GetAddressOf());

	apply_params(f);

	libra_viewport_t vp = {0.0f, 0.0f, f->out_w, f->out_h};
	d3d_saved_state st;
	st.capture(ctx.Get());
	bool ok = seh_frame(f, ctx.Get(), f->in_srv.Get(), f->out_rtv.Get(), &vp);
	st.restore(ctx.Get());
	if (!ok) {
		f->broken = true;
		obs_source_skip_video_filter(f->src);
		return;
	}

	// 3) Draw the result back into OBS
	gs_effect_t *eff = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *img = gs_effect_get_param_by_name(eff, "image");
	gs_effect_set_texture(img, gs_texrender_get_texture(f->out_tr));
	while (gs_effect_loop(eff, "Draw"))
		gs_draw_sprite(nullptr, 0, f->out_w, f->out_h);
}

static uint32_t rs_w(void *d)
{
	auto *f = (rs_filter *)d;
	obs_source_t *t = obs_filter_get_target(f->src);
	uint32_t ow, oh;
	calc_out(f, obs_source_get_base_width(t), obs_source_get_base_height(t), &ow, &oh);
	return ow;
}
static uint32_t rs_h(void *d)
{
	auto *f = (rs_filter *)d;
	obs_source_t *t = obs_filter_get_target(f->src);
	uint32_t ow, oh;
	calc_out(f, obs_source_get_base_width(t), obs_source_get_base_height(t), &ow, &oh);
	return oh;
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
	rs_info.get_defaults = rs_defaults;
	rs_info.get_properties = rs_props;
	rs_info.video_render = rs_render;
	rs_info.get_width = rs_w;
	rs_info.get_height = rs_h;
	obs_register_source(&rs_info);
	return true;
}
