//! The shipped game's world prepass binds the 128x128 `GodRaysBuffer` (82C18E50) and resolves its alpha.
//! The static occluder bitset is built from visible meshes and their primitive occluder flag. Unlike the
//! other typical UE3 prepasses, that loop has no extra screen size cutoff.
//!
//! Position-only draws leave the cleared alpha alone. Cutouts run their opacity test, and materials with
//! `bCastsGodRays` write 1 where they pass depth.
//!
//! The ray pass (82DD5868) samples the resolved alpha. n1 draws that coverage straight into R8.
//!
//! The depth test here is intentionally kept on the 128x128 grid.
//! The choice of covered sample is part of the mask.
use super::*;

// Reuse the scene's instance and bone buffers. Keep Instance's stride in sync with GpuInstance.
const WGSL: &str = r#"
struct G { view_proj: mat4x4<f32> };
struct Instance {
    model: mat4x4<f32>,
    light_base: i32,
    flags: u32,
    p1: u32,
    p2: u32,
    sc0: vec4<f32>,
    sc1: vec4<f32>,
    sc2: vec4<f32>,
    lm_xf: vec4<f32>,
    cached_shadow: vec4<u32>,
};
@group(0) @binding(0) var<uniform> g: G;
@group(0) @binding(1) var<storage, read> instances: array<Instance>;
@group(0) @binding(6) var<storage, read> bones: array<mat4x4<f32>>;

@vertex
fn vs_static(@location(0) pos: vec3<f32>, @builtin(instance_index) i: u32) -> @builtin(position) vec4<f32> {
    return g.view_proj * (instances[i].model * vec4<f32>(pos, 1.0));
}

@vertex
fn vs_skin(@location(0) pos: vec3<f32>, @location(3) bi: vec4<u32>, @location(4) bw: vec4<f32>,
           @builtin(instance_index) i: u32) -> @builtin(position) vec4<f32> {
    let b = instances[i].p1;
    let m = bones[b + bi.x] * bw.x + bones[b + bi.y] * bw.y + bones[b + bi.z] * bw.z + bones[b + bi.w] * bw.w;
    let p = (m * vec4<f32>(pos, 1.0)).xyz;
    return g.view_proj * vec4<f32>(p.xzy, 1.0);
}

@fragment
fn fs_sky() -> @location(0) f32 { return 1.0; }
"#;

pub(super) struct Coverage {
    layout: vk::PipelineLayout,
    pipes: Vec<vk::Pipeline>,
    culls: usize,
}

impl Coverage {
    pub(super) fn new(d: &ash::Device, set: vk::DescriptorSetLayout, cache: vk::PipelineCache, dyn_cull: bool) -> Result<Self> {
        let words = shaders::spirv(WGSL)?;
        unsafe {
            let layout = d.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().set_layouts(&[set]), None)?;
            let culls = if dyn_cull { 1 } else { 4 };
            let dyns = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR, vk::DynamicState::CULL_MODE, vk::DynamicState::FRONT_FACE];
            let dy = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyns[..if dyn_cull { 4 } else { 2 }]);
            let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
            let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
            let ms = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
            let ds = vk::PipelineDepthStencilStateCreateInfo::default().depth_test_enable(true).depth_write_enable(true)
                .depth_compare_op(vk::CompareOp::GREATER_OR_EQUAL);
            let formats = [vk::Format::R8_UNORM];
            let mut coverage = Self { layout, pipes: Vec::with_capacity(4 * culls), culls };
            let mut modules = Vec::new();
            let result = (|| -> Result<()> {
                let module = d.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)?;
                modules.push(module);
                let mut stage = |entry: &str| -> Result<_> {
                    let (shader, owned) = shaders::stage_module(d, module, &words, entry)?;
                    modules.extend(owned);
                    Ok(shader)
                };
                let fs = vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT)
                    .module(stage("fs_sky")?).name(c"fs_sky");
                for skin in [false, true] {
                    let (entry, name) = if skin { ("vs_skin", c"vs_skin") } else { ("vs_static", c"vs_static") };
                    let stages = [vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX)
                        .module(stage(entry)?).name(name), fs];
                    let stride = if skin { std::mem::size_of::<SkinVertex>() } else { std::mem::size_of::<Vertex>() };
                    let bindings = [vk::VertexInputBindingDescription { binding: 0, stride: stride as u32, input_rate: vk::VertexInputRate::VERTEX }];
                    let attr = |location, format, offset| vk::VertexInputAttributeDescription { location, binding: 0, format, offset };
                    let attrs = [attr(0, vk::Format::R32G32B32_SFLOAT, 0), attr(3, vk::Format::R8G8B8A8_UINT, 32), attr(4, vk::Format::R8G8B8A8_UNORM, 36)];
                    let vi = vk::PipelineVertexInputStateCreateInfo::default().vertex_binding_descriptions(&bindings)
                        .vertex_attribute_descriptions(&attrs[..if skin { 3 } else { 1 }]);
                    for sky in [false, true] {
                        let writes = if sky { vk::ColorComponentFlags::R } else { vk::ColorComponentFlags::empty() };
                        let att = [vk::PipelineColorBlendAttachmentState::default().color_write_mask(writes)];
                        let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
                        for cull in 0..culls {
                            let rs = vk::PipelineRasterizationStateCreateInfo::default().polygon_mode(vk::PolygonMode::FILL)
                                .cull_mode(cull_mode(cull & 1 != 0)).front_face(front_face(cull & 2 != 0)).line_width(1.0);
                            let mut rendering = vk::PipelineRenderingCreateInfo::default().color_attachment_formats(&formats)
                                .depth_attachment_format(DEPTH_FORMAT);
                            let info = vk::GraphicsPipelineCreateInfo::default().stages(&stages[..1 + usize::from(sky)])
                                .vertex_input_state(&vi).input_assembly_state(&ia).viewport_state(&vp).rasterization_state(&rs)
                                .multisample_state(&ms).depth_stencil_state(&ds).color_blend_state(&cb)
                                .dynamic_state(&dy).layout(layout).push_next(&mut rendering);
                            coverage.pipes.push(d.create_graphics_pipelines(cache, &[info], None)
                                .map_err(|(_, e)| anyhow!("god-rays mask pipeline: {e}"))?[0]);
                        }
                    }
                }
                Ok(())
            })();
            for module in modules {
                d.destroy_shader_module(module, None);
            }
            if let Err(e) = result {
                coverage.destroy(d);
                return Err(e);
            }
            Ok(coverage)
        }
    }

    pub(super) unsafe fn destroy(&mut self, d: &ash::Device) {
        unsafe {
            for pipe in self.pipes.drain(..) { d.destroy_pipeline(pipe, None); }
            d.destroy_pipeline_layout(self.layout, None);
        }
    }
}

fn cull_mode(two_sided: bool) -> vk::CullModeFlags {
    if two_sided { vk::CullModeFlags::NONE } else { vk::CullModeFlags::BACK }
}

fn front_face(mirrored: bool) -> vk::FrontFace {
    if mirrored { vk::FrontFace::CLOCKWISE } else { vk::FrontFace::COUNTER_CLOCKWISE }
}

impl Renderer {
    pub(super) fn record_god_mask(&self, cmd: vk::CommandBuffer, set0: vk::DescriptorSet) {
        let d = &self.device;
        let mask = self.god_mask.as_ref().unwrap();
        let depth = self.god_depth.as_ref().unwrap();
        let coverage = &self.god_coverage;
        let color = vk::ImageAspectFlags::COLOR;
        let da = vk::ImageAspectFlags::DEPTH;
        let cl = vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL;
        let dl = vk::ImageLayout::DEPTH_ATTACHMENT_OPTIMAL;
        let read = vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
        let undef = vk::ImageLayout::UNDEFINED;
        let empty = vk::AccessFlags::empty();
        let cw = vk::AccessFlags::COLOR_ATTACHMENT_WRITE;
        let dw = vk::AccessFlags::DEPTH_STENCIL_ATTACHMENT_WRITE;
        let flags = vk::DependencyFlags::empty();
        let ca = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT;
        let fp = vk::PipelineStageFlags::FRAGMENT_SHADER;
        let tests = vk::PipelineStageFlags::EARLY_FRAGMENT_TESTS | vk::PipelineStageFlags::LATE_FRAGMENT_TESTS;
        let area = vk::Rect2D { offset: vk::Offset2D::default(), extent: vk::Extent2D { width: GOD_GRID, height: GOD_GRID } };
        let catt = [vk::RenderingAttachmentInfo::default().image_view(mask.view).image_layout(cl)
            .load_op(vk::AttachmentLoadOp::CLEAR).store_op(vk::AttachmentStoreOp::STORE)
            .clear_value(vk::ClearValue { color: vk::ClearColorValue { float32: [0.0; 4] } })];
        let datt = vk::RenderingAttachmentInfo::default().image_view(depth.view).image_layout(dl)
            .load_op(vk::AttachmentLoadOp::CLEAR).store_op(vk::AttachmentStoreOp::DONT_CARE)
            .clear_value(vk::ClearValue { depth_stencil: vk::ClearDepthStencilValue { depth: 0.0, stencil: 0 } });
        unsafe {
            d.cmd_pipeline_barrier(cmd, fp | ca | tests, ca | tests, flags, &[], &[], &[
                layout_barrier(mask.image, color, undef, cl, empty, cw),
                layout_barrier(depth.image, da, undef, dl, empty, dw),
            ]);
            d.cmd_begin_rendering(cmd, &vk::RenderingInfo::default().render_area(area).layer_count(1)
                .color_attachments(&catt).depth_attachment(&datt));
            d.cmd_set_viewport(cmd, 0, &[vk::Viewport {
                // Xenos PIX_CENTER = D3DZero here.
                // Xenia Canary applies +1/128 in clip x and -1/128 in clip y.
                x: 0.5, y: 0.5, width: GOD_GRID as f32, height: GOD_GRID as f32, min_depth: 0.0, max_depth: 1.0,
            }]);
            d.cmd_set_scissor(cmd, 0, &[area]);
            let mut pipe = vk::Pipeline::null();
            let mut layout = vk::PipelineLayout::null();
            let mut mesh = (false, NONE);
            let mut raster = None;
            let mut mat = NONE;
            let mut lm = vk::DescriptorSet::null();
            for &(dr, sky) in &self.god_draws {
                let (k, masked) = (dr.key, dr.key.blend == 1);
                let (next_pipe, next_layout) = if masked {
                    // Cutout geometry needs the same opacity mask it uses in the scene.
                    // Keep shader compilation off the render thread let the surface contribute after the pipeline is ready!
                    if k.shader == NO_SHADER { continue; }
                    let mut key = Self::scene_key(&k, self.dyn_cull);
                    key.god_mask = Some(sky);
                    key.depth_read_only = false;
                    key.masks = false;
                    let Some(p) = self.store.pipe_lookup(crate::store::AnyKeyRef::Scene(key)) else {
                        self.store.want_scene_pipe(key);
                        continue;
                    };
                    let (_, l) = self.store.mat_layout(self.store.ntex_of(k.shader)).unwrap();
                    (p, l)
                } else {
                    let c = if self.dyn_cull { 0 } else { usize::from(k.two_sided) | usize::from(k.mirrored) << 1 };
                    let i = (usize::from(k.skin) * 2 + usize::from(sky)) * coverage.culls + c;
                    (coverage.pipes[i], coverage.layout)
                };
                if pipe != next_pipe {
                    d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, next_pipe);
                    pipe = next_pipe;
                }
                if layout != next_layout {
                    layout = next_layout;
                    d.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, layout, 0, &[set0], &[]);
                    mat = NONE;
                    lm = vk::DescriptorSet::null();
                }
                if masked && (mat != dr.mat || lm != dr.lm) {
                    d.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, layout, 1,
                        &[dr.lm, self.materials[dr.mat as usize].set], &[]);
                    mat = dr.mat;
                    lm = dr.lm;
                }
                if self.dyn_cull && raster != Some((k.two_sided, k.mirrored)) {
                    d.cmd_set_cull_mode(cmd, cull_mode(k.two_sided));
                    d.cmd_set_front_face(cmd, front_face(k.mirrored));
                    raster = Some((k.two_sided, k.mirrored));
                }
                if mesh != (k.skin, dr.mesh) {
                    let m = if k.skin { &self.skin_meshes[dr.mesh as usize] } else { &self.meshes[dr.mesh as usize] };
                    d.cmd_bind_vertex_buffers(cmd, 0, &[m.vbuf.buffer], &[0]);
                    d.cmd_bind_index_buffer(cmd, m.ibuf.buffer, 0, vk::IndexType::UINT32);
                    mesh = (k.skin, dr.mesh);
                }
                d.cmd_draw_indexed(cmd, dr.index_count, 1, dr.first_index, 0, dr.instance);
            }
            d.cmd_end_rendering(cmd);
            d.cmd_pipeline_barrier(cmd, ca, fp, flags, &[], &[], &[
                layout_barrier(mask.image, color, cl, read, cw, vk::AccessFlags::SHADER_READ),
            ]);
        }
    }
}
