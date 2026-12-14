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

/// The "God rays" setting as last given by the host (`n1_set_god_rays`, then every frame's target). Off: cutout mask
/// pipelines are not built ahead and static meshes are uploaded without their position copy. Turned on later, a missing
/// pipeline is built on first use and such a mesh is drawn from its interleaved vertices: the same mask.
static SETTING: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(true);

pub(crate) fn set_setting(on: bool) {
    SETTING.store(on, std::sync::atomic::Ordering::Relaxed);
}

pub(crate) fn setting_on() -> bool {
    SETTING.load(std::sync::atomic::Ordering::Relaxed)
}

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
            let mut coverage = Self { layout, pipes: Vec::with_capacity(6 * culls), culls };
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
                // Kinds: 0 static (interleaved `Vertex`), 1 skinned, 2 static from the mesh's position-only copy (`GpuMesh::pos_at`).
                for kind in 0..3 {
                    let skin = kind == 1;
                    let (entry, name) = if skin { ("vs_skin", c"vs_skin") } else { ("vs_static", c"vs_static") };
                    let stages = [vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX)
                        .module(stage(entry)?).name(name), fs];
                    let stride = match kind {
                        0 => std::mem::size_of::<Vertex>(),
                        1 => std::mem::size_of::<SkinVertex>(),
                        _ => std::mem::size_of::<[f32; 3]>(),
                    };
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

/// Group key of a position-only mask draw: draws with equal keys become one instanced draw.
fn batch_key(d: &Draw) -> (bool, bool, bool, u32, u32, u32) {
    (d.key.skin, d.key.two_sided, d.key.mirrored, d.mesh, d.first_index, d.index_count)
}

/// See `Renderer::batch_god_draws`. `insts` gets the copies; `out` the draws in order (draw, writes sky, instance count).
fn batch(draws: &[(Draw, bool)], insts: &mut Vec<GpuInstance>, out: &mut Vec<(Draw, bool, u32)>) {
    out.clear();
    if !draws.iter().any(|&(_, sky)| sky) {
        return;
    }
    let mut pos: Vec<((bool, bool, bool, u32, u32, u32), u32)> = Vec::new();
    for sky in [false, true] {
        pos.clear();
        pos.extend(draws.iter().filter(|(d, s)| *s == sky && d.key.blend != 1).map(|(d, _)| (batch_key(d), d.instance)));
        pos.sort_unstable();
        let mut i = 0;
        while i < pos.len() {
            let mut j = i + 1;
            while j < pos.len() && pos[j].0 == pos[i].0 {
                j += 1;
            }
            let (key, first) = pos[i];
            let (skin, two_sided, mirrored, mesh, first_index, index_count) = key;
            let instance = if j - i == 1 {
                first
            } else {
                let base = insts.len() as u32;
                for &(_, inst) in &pos[i..j] {
                    let g = insts[inst as usize];
                    insts.push(g);
                }
                base
            };
            let draw = Draw {
                key: Key { shader: NO_SHADER, blend: 0, two_sided, mirrored, skin, soft: false, masks: false },
                mat: NONE,
                lm: vk::DescriptorSet::null(),
                mesh,
                first_index,
                index_count,
                instance,
                depth: 0.0,
                casts_shadow: false,
            };
            out.push((draw, sky, (j - i) as u32));
            i = j;
        }
        out.extend(draws.iter().filter(|(d, s)| *s == sky && d.key.blend == 1).map(|&(d, s)| (d, s, 1)));
    }
}

impl Renderer {
    /// pr65opt: the mask pass's draws for this frame, from `god_draws` (called at the end of `build`, before the instance
    /// upload). The mask comes out the same in any draw order as long as every draw that doesn't write sky comes before
    /// every one that does: those only write depth (the position-only pipelines have no colour writes, and `fs_god_block`
    /// writes the 0 the target was cleared to), and a sky texel is 1 when any sky-writing fragment is at least as near as
    /// the nearest occluder there. So:
    /// - no sky writer in view: no draws at all, the cleared mask is the result;
    /// - position-only occluders that share a mesh range and cull state become one instanced draw. Their instances are
    ///   copied (bit for bit) to the end of `gpu_insts`, so each copy transforms its vertices exactly as before;
    /// - cutouts keep one draw each (their material pipelines and descriptor sets), after the position-only draws of
    ///   their group, as in PR #65's sort.
    pub(super) fn batch_god_draws(&mut self) {
        batch(&self.god_draws, &mut self.gpu_insts, &mut self.god_batches);
    }

    pub(super) fn record_god_mask(&self, cmd: vk::CommandBuffer, set0: vk::DescriptorSet, ab: u32) {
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
            let mut mesh = (false, false, NONE);
            let mut raster = None;
            let mut mat = NONE;
            let mut lm = vk::DescriptorSet::null();
            // A/B arm `godbatch` (A): PR #65's list, one draw per section, from the interleaved vertices; `godnone` (A): no draws.
            let compact = ab & crate::ab::GOD_UNBATCHED == 0;
            let unbatched: Vec<(Draw, bool, u32)>;
            let list: &[(Draw, bool, u32)] = if ab & crate::ab::GOD_NONE != 0 {
                &[]
            } else if ab & crate::ab::GOD_UNBATCHED != 0 {
                unbatched = self.god_draws.iter().map(|&(d, s)| (d, s, 1)).collect();
                &unbatched
            } else {
                &self.god_batches
            };
            for &(dr, sky, count) in list {
                let (k, masked) = (dr.key, dr.key.blend == 1);
                let (next_pipe, next_layout) = if masked {
                    // Cutout geometry needs the same opacity mask it uses in the scene.
                    // Keep shader compilation off the render thread let the surface contribute after the pipeline is ready!
                    if k.shader == NO_SHADER { continue; }
                    let mut key = Self::scene_key(&k, self.dyn_cull);
                    key.god_mask = Some(sky);
                    key.depth_read_only = false;
                    key.masks = false; // the mask's fragment entry doesn't read cached static lights: one pipeline per material (the one the loading screen builds)
                    let Some(p) = self.store.pipe_lookup(crate::store::AnyKeyRef::Scene(key)) else {
                        self.store.want_scene_pipe(key);
                        continue;
                    };
                    let (_, l) = self.store.mat_layout(self.store.ntex_of(k.shader)).unwrap();
                    (p, l)
                } else {
                    let c = if self.dyn_cull { 0 } else { usize::from(k.two_sided) | usize::from(k.mirrored) << 1 };
                    let kind = if k.skin {
                        1
                    } else if compact && self.meshes[dr.mesh as usize].pos_at.is_some() {
                        2
                    } else {
                        0
                    };
                    let i = (kind * 2 + usize::from(sky)) * coverage.culls + c;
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
                // A static position-only draw reads the mesh's position copy; cutouts (their material's vertex shader) and
                // skinned draws read the interleaved vertices.
                let m = if k.skin { &self.skin_meshes[dr.mesh as usize] } else { &self.meshes[dr.mesh as usize] };
                let pos_at = m.pos_at.filter(|_| compact && !k.skin && !masked);
                let pos_only = pos_at.is_some();
                if mesh != (k.skin, pos_only, dr.mesh) {
                    d.cmd_bind_vertex_buffers(cmd, 0, &[m.vbuf.buffer], &[pos_at.unwrap_or(0)]);
                    d.cmd_bind_index_buffer(cmd, m.ibuf.buffer, 0, vk::IndexType::UINT32);
                    mesh = (k.skin, pos_only, dr.mesh);
                }
                d.cmd_draw_indexed(cmd, dr.index_count, count, dr.first_index, 0, dr.instance);
            }
            d.cmd_end_rendering(cmd);
            d.cmd_pipeline_barrier(cmd, ca, fp, flags, &[], &[], &[
                layout_barrier(mask.image, color, cl, read, cw, vk::AccessFlags::SHADER_READ),
            ]);
        }
    }
}

#[cfg(test)]
mod batch_tests {
    use super::*;

    fn inst(tag: f32) -> GpuInstance {
        let mut model = [0.0; 16];
        model[0] = tag;
        GpuInstance { model, light_base: 0, flags: 0, p1: tag as u32, p2: 0, sc: [[0.0; 4]; 3], lm_xf: [0.0; 4], cached_shadow: [0; 4] }
    }

    fn draw(mesh: u32, first: u32, count: u32, instance: u32, blend: u8, two_sided: bool) -> Draw {
        Draw {
            key: Key { shader: 7, blend, two_sided, mirrored: false, skin: false, soft: false, masks: false },
            mat: 3,
            lm: vk::DescriptorSet::null(),
            mesh,
            first_index: first,
            index_count: count,
            instance,
            depth: 1.0,
            casts_shadow: false,
        }
    }

    /// The (instance model tag, mesh range, sky) of every vertex batch the list draws, sorted: the set of triangles and
    /// transforms the mask rasterizes.
    fn expand(list: &[(Draw, bool, u32)], insts: &[GpuInstance]) -> Vec<(u32, u32, u32, u32, bool, bool, u8)> {
        let mut v: Vec<_> = list
            .iter()
            .flat_map(|&(d, sky, n)| {
                (0..n).map(move |k| (d, sky, d.instance + k))
            })
            .map(|(d, sky, i)| (insts[i as usize].model[0] as u32, d.mesh, d.first_index, d.index_count, sky, d.key.two_sided, d.key.blend))
            .collect();
        v.sort_unstable();
        v
    }

    #[test]
    fn batches_draw_the_same_triangles_with_sky_last() {
        let mut insts: Vec<GpuInstance> = (0..6).map(|i| inst(i as f32 + 1.0)).collect();
        let draws = vec![
            (draw(1, 0, 30, 0, 0, false), false),
            (draw(1, 0, 30, 2, 0, false), false),
            (draw(1, 0, 30, 4, 0, false), false),
            (draw(1, 30, 12, 4, 0, false), false), // another section: its own draw
            (draw(1, 0, 30, 5, 0, true), false),   // two-sided: other cull state
            (draw(2, 0, 9, 1, 1, false), false),   // cutout: one draw, keeps its material
            (draw(3, 0, 6, 3, 0, false), true),    // sky writer
        ];
        let before = insts.len();
        let mut out = Vec::new();
        batch(&draws, &mut insts, &mut out);
        assert_eq!(insts.len(), before + 3, "one copy per instance of the 3-instance batch");
        assert_eq!(out.len(), 5);
        let one: Vec<_> = draws.iter().map(|&(d, s)| (d, s, 1)).collect();
        assert_eq!(expand(&out, &insts), expand(&one, &insts));
        let first_sky = out.iter().position(|o| o.1).unwrap();
        assert!(out[first_sky..].iter().all(|o| o.1), "every sky draw after every other draw");
        let cut = out.iter().find(|o| o.0.key.blend == 1).unwrap().0;
        assert_eq!((cut.mat, cut.key.shader, cut.instance), (3, 7, 1));
        for (i, g) in insts[before..].iter().enumerate() {
            assert_eq!(g.model[0] as u32, [1, 3, 5][i], "the copies are the batched instances, bit for bit");
        }
    }

    #[test]
    fn no_sky_writer_means_no_draws() {
        let mut insts: Vec<GpuInstance> = (0..2).map(|i| inst(i as f32)).collect();
        let draws = vec![(draw(1, 0, 30, 0, 0, false), false), (draw(1, 0, 30, 1, 0, false), false)];
        let mut out = vec![(draw(9, 0, 3, 0, 0, false), true, 1)];
        batch(&draws, &mut insts, &mut out);
        assert!(out.is_empty());
        assert_eq!(insts.len(), 2);
    }
}
