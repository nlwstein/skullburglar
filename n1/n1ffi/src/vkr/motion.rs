use super::*;

// Classic mode treats cleared velocity pixels as camera motion.
// Meshes with MotionBlurScale == 0 write (0.5, 0.5) so the composite leaves them sharp.
// See 82D1D038 and PS 9632ab8ada7fb106.
pub(crate) const FORMAT: vk::Format = vk::Format::R16G16_UNORM;
const VELOCITY_WGSL: &str = include_str!("../velocity.wgsl");
const VELOCITY_VERTEX: &str = include_str!("../velocity_vertex.wgsl");
const POST_AT: usize = crate::light::POST_VECS - 6;
const IDENTITY: [f32; 16] = [1., 0., 0., 0., 0., 1., 0., 0., 0., 0., 1., 0., 0., 0., 0., 1.];

#[derive(Clone, Copy, Debug)]
pub struct View {
    seq: u32,
    state: u32,
    scene: u32,
    time: f32,
    world_time: f32,
    eye: [f32; 3],
    axes: [[f32; 3]; 3],
    vp: [f32; 16],
    settings: [f32; 4],
    stretch: bool,
    enhanced: bool,
}

impl View {
    pub(crate) fn from_camera(c: &crate::N1Camera, vp: [f32; 16]) -> Option<Self> {
        let [amount, max_velocity, _, _] = c.motion_blur;
        (c.motion_seq != 0 && c.motion_state != 0 && c.motion_time.is_finite()
            && c.motion_world_time.is_finite() && c.motion_blur.iter().all(|x| x.is_finite())
            && amount > 0.0 && max_velocity * 0.0125 > 0.0001).then(|| Self {
                seq: c.motion_seq,
                state: c.motion_state,
                scene: c.motion_scene,
                time: c.motion_time,
                world_time: c.motion_world_time,
                eye: c.location,
                axes: std::array::from_fn(|i| [c.view[i], c.view[i + 4], c.view[i + 8]]),
                vp,
                settings: c.motion_blur,
                stretch: c.motion_stretch != 0 && !crate::ab::enabled(),
                enhanced: c.motion_mode == 2,
            })
    }

    fn interval(&self, old: &Self) -> Option<f32> {
        let dt = self.time - old.time;
        let cosine = self.settings[2].clamp(0.0, 180.0).to_radians().cos();
        let distance = distance_sq(self.eye, old.eye);
        (old.state == self.state && old.scene == self.scene && old.enhanced == self.enhanced
            && self.world_time > old.world_time && (0.0001..=0.25).contains(&dt)
            && distance <= self.settings[3].powi(2)
            && self.axes.iter().zip(old.axes).all(|(a, b)| a.iter().zip(b).map(|(x, y)| x * y).sum::<f32>() >= cosine))
            .then_some(dt)
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Hash)]
pub(super) struct Key {
    pub attachment: u32,
    pub mesh: u32,
    pub skin: bool,
}

#[derive(Clone, Copy, Default)]
pub(super) struct Pose {
    pub transform: [f32; 16],
    pub scale: f32,
    pub bounds: ([f32; 3], f32),
    pub bones: [u32; 2],
    pub lod: u32,
}

impl Pose {
    fn palette<'a>(&self, bones: &'a [[f32; 16]]) -> Option<&'a [[f32; 16]]> {
        let [base, count] = self.bones.map(|i| i as usize);
        (count != 0).then(|| bones.get(base..base + count)).flatten()
    }
}

fn distance_sq(a: [f32; 3], b: [f32; 3]) -> f32 {
    a.into_iter().zip(b).map(|(x, y)| (x - y).powi(2)).sum()
}

#[derive(Default)]
struct Snapshot {
    view: Option<View>,
    poses: HashMap<Key, Pose>,
    bones: Vec<[f32; 16]>,
}

struct History {
    rect: vk::Rect2D,
    current: Snapshot,
    previous: Snapshot,
    serial: u64,
}

impl History {
    fn advance(&mut self, view: View, objects: &[Option<(Key, Pose)>], bones: &[[f32; 16]]) {
        // More assets may have loaded since the last draw. If it's still the same scene snapshot, keep the same two frames.
        if self.current.view.is_some_and(|old| old.seq == view.seq && old.state == view.state
            && old.scene == view.scene && old.enhanced == view.enhanced) {
            return;
        }
        std::mem::swap(&mut self.current, &mut self.previous);
        self.current.view = Some(view);
        self.current.poses.clear();
        self.current.poses.extend(objects.iter().flatten().copied().filter(|(k, _)| k.attachment != 0));
        self.current.bones.clear();
        if view.enhanced { self.current.bones.extend_from_slice(bones); }
    }
}

#[repr(C)]
#[derive(Clone, Copy, bytemuck::Pod, bytemuck::Zeroable)]
struct Push {
    project_previous: [f32; 16],
    world_previous: [[f32; 4]; 3],
    velocity_scale: [f32; 2],
    stretch: f32,
    // 0 uses the current bones. 1 also checks for rear-facing vertices.
    // For values >= 2, subtract 2 to get the previous palette's base index.
    previous_pose: u32,
}

pub(crate) const PUSH_RANGE: vk::PushConstantRange = vk::PushConstantRange {
    stage_flags: vk::ShaderStageFlags::VERTEX,
    offset: 0,
    size: std::mem::size_of::<Push>() as u32,
};

pub(crate) fn velocity_blend() -> vk::PipelineColorBlendAttachmentState {
    vk::PipelineColorBlendAttachmentState::default()
        .blend_enable(true)
        .src_color_blend_factor(vk::BlendFactor::ONE)
        .dst_color_blend_factor(vk::BlendFactor::ONE)
        .color_blend_op(vk::BlendOp::MAX)
        .color_write_mask(vk::ColorComponentFlags::R | vk::ColorComponentFlags::G)
}

pub(super) struct Frame {
    post: [[f32; 4]; 6],
    objects: Vec<Option<Push>>,
    pub(super) previous_bones: Vec<[f32; 16]>,
}

impl Frame {
    pub(super) fn write_post(&self, block: &mut [[f32; 4]], offset: [f32; 2]) {
        block[POST_AT..].copy_from_slice(&self.post);
        block[POST_AT + 5][..2].copy_from_slice(&offset);
    }

    pub(super) fn objects(&self) -> bool {
        self.post[4][3] != 0.0
    }
}

#[derive(Default)]
pub(super) struct MotionBlur {
    history: HashMap<(i32, i32), History>,
    pipes: Option<Pipelines>,
    image: Option<Rt>,
    failed: bool,
}

impl MotionBlur {
    pub(super) fn frame(
        &mut self, view: Option<View>, rect: vk::Rect2D, objects: &[Option<(Key, Pose)>], bones: &[[f32; 16]],
        serial: u64,
    ) -> Option<Frame> {
        let Some(view) = view.filter(|_| !self.failed) else {
            self.history.remove(&(rect.offset.x, rect.offset.y));
            return None;
        };
        self.history.retain(|_, h| serial.saturating_sub(h.serial) <= 120);
        let h = self.history.entry((rect.offset.x, rect.offset.y)).or_insert_with(|| History {
            rect, current: Snapshot::default(), previous: Snapshot::default(), serial,
        });
        if rect != h.rect {
            h.current = Snapshot::default();
            h.previous = Snapshot::default();
            h.rect = rect;
        }
        h.serial = serial;
        h.advance(view, objects, bones);
        let old = h.previous.view?;
        let dt = view.interval(&old)?;
        let [amount, max_vel, _, _] = view.settings;
        if view.enhanced {
            return enhanced_frame(&view, &h.previous, rect, objects, bones, dt);
        }
        let scale = amount * 0.5 / (30.0 * dt);
        // Retail scales stretch to the same 30 fps reference as velocity (StretchTimeScale.x at 82D1CD70).
        let stretch = if view.stretch { 1.6 * amount / (30.0 * dt) } else { 0.0 };
        let limit_x = max_vel * 0.0125;
        let limit_y = limit_x * rect.extent.height as f32 / rect.extent.width as f32;
        let camera_moves = view.vp != old.vp;
        let mut draws_objects = false;
        let draw_objects = objects.iter().map(|candidate| {
            let (key, pose) = (*candidate)?;
            let last = h.previous.poses.get(&key).filter(|last| {
                // A jump this large is probably a teleport or a reused attachment.
                // Using the old position results in streaking across the screen.
                distance_sq(last.bounds.0, pose.bounds.0) <= (4.0 * pose.bounds.1 + 50.0).powi(2)
            });
            let component = if pose.scale.is_finite() { pose.scale } else { 1.0 };
            let last_model = last.map_or(pose.transform, |p| p.transform);
            let moved = last_model != pose.transform;
            if !moved && (component - 1.0).abs() < 0.0001 {
                return None;
            }
            let previous = if key.skin {
                // Retail uses the current bones for both positions (see VS 57fa67bb4debde07).
                // n1's bones already include the current LocalToWorld, so back it out before applying the previous one.
                if moved { scenekit::mul(&scenekit::inverse(&pose.transform)?, &last_model) } else { IDENTITY }
            } else {
                last_model
            };
            draws_objects = true;
            Some(Push {
                project_previous: scenekit::mul(&previous, &old.vp),
                world_previous: std::array::from_fn(|j| std::array::from_fn(|i| previous[i * 4 + j])),
                velocity_scale: [scale * component / limit_x, scale * component / limit_y],
                stretch,
                previous_pose: u32::from(moved),
            })
        }).collect();
        if !camera_moves && !draws_objects {
            return None;
        }
        let reprojection = scenekit::mul(&scenekit::inverse(&view.vp)?, &old.vp);
        let mut post = [[0.0; 4]; 6];
        for (row, v) in post[..4].iter_mut().zip(reprojection.chunks_exact(4)) {
            row.copy_from_slice(v);
        }
        post[4] = [scale, limit_x, limit_y, if draws_objects { 1.0 } else { 0.0 }];
        Some(Frame { post, objects: draw_objects, previous_bones: Vec::new() })
    }

    pub(super) fn disable(&mut self) {
        self.failed = true;
        self.history.clear();
    }

    pub(super) fn image(&self) -> Option<&Rt> { self.image.as_ref() }

    pub(super) unsafe fn destroy(&mut self, d: &ash::Device) -> Option<Rt> {
        if let Some(p) = self.pipes.take() { unsafe { p.destroy(d) }; }
        self.image.take()
    }
}

fn enhanced_frame(
    view: &View, old: &Snapshot, rect: vk::Rect2D, objects: &[Option<(Key, Pose)>], bones: &[[f32; 16]],
    dt: f32,
) -> Option<Frame> {
    // A 180 degree shutter at 30 fps gives 0.16666667 ms of exposure.
    // The 0.25 converts NDC to UVs (0.5) and gives us the distance from the center to one end of the streak (another 0.5).
    const EXPOSURE: f32 = 1.0 / 60.0;
    let scale = EXPOSURE * 0.25 / dt;
    let limit_x = 12.0 / 1280.0;
    let limit_y = limit_x * rect.extent.width as f32 / rect.extent.height as f32;
    let mut previous_bones = Vec::new();
    let objects: Vec<_> = objects.iter().map(|candidate| {
        let (key, pose) = (*candidate)?;
        let last = old.poses.get(&key)?;
        if distance_sq(last.bounds.0, pose.bounds.0) > (4.0 * pose.bounds.1 + 50.0).powi(2) {
            return None;
        }
        let component = if pose.scale.is_finite() { pose.scale.max(0.0) } else { 1.0 };
        // Use the current camera for both poses so a camera turn doesn't show up as object motion.
        let (previous, strength, previous_pose) = if key.skin {
            let (now, prev) = (pose.palette(bones)?, last.palette(&old.bones)?);
            let same_root = pose.transform == last.transform;
            if pose.lod == last.lod && prev.len() == now.len() {
                if now == prev { return None; }
                let mut previous = view.vp;
                let strength = if component > 0.0 {
                    component
                } else {
                    // The player normally has MotionBlurScale == 0. Keep a little limb blur but subtract root motion
                    // so following the player with the camera doesn't smear the whole character.
                    if !same_root {
                        let rebase = scenekit::mul(&scenekit::inverse(&last.transform)?, &pose.transform);
                        previous = scenekit::mul(&rebase, &view.vp);
                    }
                    0.5
                };
                let base = (bones.len() + previous_bones.len()) as u32;
                previous_bones.extend_from_slice(prev);
                (previous, strength, 2 + base)
            } else {
                if component == 0.0 || same_root { return None; }
                let root = scenekit::mul(&scenekit::inverse(&pose.transform)?, &last.transform);
                (scenekit::mul(&root, &view.vp), component, 0)
            }
        } else {
            if component == 0.0 || pose.transform == last.transform { return None; }
            (scenekit::mul(&last.transform, &view.vp), component, 0)
        };
        Some(Push {
            project_previous: previous,
            world_previous: [[0.0; 4]; 3],
            velocity_scale: [scale * strength / limit_x, scale * strength / limit_y],
            stretch: 0.0,
            previous_pose,
        })
    }).collect();
    if objects.iter().all(Option::is_none) { return None; }
    let mut post = [[0.0; 4]; 6];
    post[4] = [1.0, limit_x, limit_y, 1.0];
    post[5][2] = 1.0;
    Some(Frame { post, objects, previous_bones })
}

struct Pipelines {
    layout: vk::PipelineLayout,
    pipes: Vec<vk::Pipeline>,
    culls: usize,
}

impl Pipelines {
    fn new(d: &ash::Device, set: vk::DescriptorSetLayout, cache: vk::PipelineCache, dyn_cull: bool) -> Result<Self> {
        let source = VELOCITY_WGSL.replace("{{VELOCITY_COMMON}}", VELOCITY_VERTEX);
        let words = shaders::spirv_caps(&source, naga::valid::Capabilities::IMMEDIATES)?;
        unsafe {
            let module = d.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)?;
            let range = [PUSH_RANGE];
            let layout = d.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().set_layouts(&[set])
                .push_constant_ranges(&range), None).inspect_err(|_| d.destroy_shader_module(module, None))?;
            let culls = if dyn_cull { 1 } else { 4 };
            let mut p = Self { layout, pipes: Vec::with_capacity(4 * culls), culls };
            let mut modules = vec![module];
            let result = (|| -> Result<()> {
                let mut stage = |entry| -> Result<_> {
                    let (shader, owned) = shaders::stage_module(d, module, &words, entry)?;
                    modules.extend(owned);
                    Ok(shader)
                };
                let fs = vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT)
                    .module(stage("fs_velocity")?).name(c"fs_velocity");
                let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
                let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
                let ms = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
                let att = [velocity_blend()];
                let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
                let states = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR,
                    vk::DynamicState::CULL_MODE, vk::DynamicState::FRONT_FACE];
                let dy = vk::PipelineDynamicStateCreateInfo::default()
                    .dynamic_states(&states[..if dyn_cull { 4 } else { 2 }]);
                let formats = [FORMAT];
                for skin in [false, true] {
                    let (entry, name) = if skin { ("vs_skin", c"vs_skin") } else { ("vs_static", c"vs_static") };
                    let stages = [vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX)
                        .module(stage(entry)?).name(name), fs];
                    let stride = if skin { std::mem::size_of::<SkinVertex>() } else { std::mem::size_of::<Vertex>() };
                    let bindings = [vk::VertexInputBindingDescription { binding: 0, stride: stride as u32, input_rate: vk::VertexInputRate::VERTEX }];
                    let attr = |location, format, offset| vk::VertexInputAttributeDescription { location, binding: 0, format, offset };
                    let attrs = [attr(0, vk::Format::R32G32B32_SFLOAT, 0), attr(1, vk::Format::R32G32B32_SFLOAT, 12),
                        attr(3, vk::Format::R8G8B8A8_UINT, 32),
                        attr(4, vk::Format::R8G8B8A8_UNORM, 36)];
                    let vi = vk::PipelineVertexInputStateCreateInfo::default().vertex_binding_descriptions(&bindings)
                        .vertex_attribute_descriptions(&attrs[..if skin { 4 } else { 2 }]);
                    for compare in [vk::CompareOp::EQUAL, vk::CompareOp::GREATER_OR_EQUAL] {
                        let ds = vk::PipelineDepthStencilStateCreateInfo::default()
                            .depth_test_enable(true).depth_compare_op(compare);
                        for cull in 0..culls {
                            let rs = vk::PipelineRasterizationStateCreateInfo::default().polygon_mode(vk::PolygonMode::FILL)
                                .cull_mode(cull_mode(cull & 1 != 0)).front_face(front_face(cull & 2 != 0))
                                .line_width(1.0);
                            let mut rendering = vk::PipelineRenderingCreateInfo::default().color_attachment_formats(&formats)
                                .depth_attachment_format(DEPTH_FORMAT);
                            let info = vk::GraphicsPipelineCreateInfo::default().stages(&stages).vertex_input_state(&vi)
                                .input_assembly_state(&ia).viewport_state(&vp).rasterization_state(&rs).depth_stencil_state(&ds)
                                .multisample_state(&ms).color_blend_state(&cb).dynamic_state(&dy).layout(layout).push_next(&mut rendering);
                            p.pipes.push(d.create_graphics_pipelines(cache, &[info], None).map_err(|(partial, e)| {
                                for pipe in partial { d.destroy_pipeline(pipe, None); }
                                anyhow!("velocity pipeline: {e}")
                            })?[0]);
                        }
                    }
                }
                Ok(())
            })();
            for module in modules { d.destroy_shader_module(module, None); }
            if let Err(e) = result { p.destroy(d); return Err(e); }
            Ok(p)
        }
    }

    unsafe fn destroy(self, d: &ash::Device) {
        unsafe {
            for pipe in self.pipes { d.destroy_pipeline(pipe, None); }
            d.destroy_pipeline_layout(self.layout, None);
        }
    }
}

impl Renderer {
    pub(super) fn ensure_velocity(&mut self, w: u32, h: u32) -> Result<()> {
        if self.motion.pipes.is_none() {
            let _use = self.store.cache_use.read().unwrap_or_else(|p| p.into_inner());
            self.motion.pipes = Some(Pipelines::new(&self.device, self.set0_layout, self.store.cache, self.dyn_cull)?);
        }
        if !self.motion.image.as_ref().is_some_and(|r| r.width == w && r.height == h) {
            let next = self.rt(FORMAT, w, h, false, "n1 velocity")?;
            if let Some(old) = self.motion.image.replace(next) {
                self.defer(Garbage::Image(old.image, old.view, old.alloc));
            }
        }
        Ok(())
    }

    pub(super) fn record_velocity(&self, cmd: vk::CommandBuffer, set0: vk::DescriptorSet, frame: &Frame, rect: vk::Rect2D) -> u32 {
        let p = self.motion.pipes.as_ref().unwrap();
        let rt = self.motion.image().unwrap();
        let depth = self.depth.as_ref().unwrap();
        let d = &self.device;
        let cl = vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL;
        let dl = vk::ImageLayout::DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        let color = [vk::RenderingAttachmentInfo::default().image_view(rt.view).image_layout(cl)
            .load_op(vk::AttachmentLoadOp::CLEAR).store_op(vk::AttachmentStoreOp::STORE)];
        let depth = vk::RenderingAttachmentInfo::default().image_view(depth.view).image_layout(dl)
            .load_op(vk::AttachmentLoadOp::LOAD).store_op(vk::AttachmentStoreOp::NONE);
        // Resolved depth comes from MSAA sample 0.
        let [x, y] = self.depth_sample_offset();
        let viewport = [vk::Viewport { x: -x, y: -y, width: rect.extent.width as f32,
            height: rect.extent.height as f32, min_depth: 0.0, max_depth: 1.0 }];
        let mut count = 0;
        unsafe {
            d.cmd_begin_rendering(cmd, &vk::RenderingInfo::default().render_area(rect).layer_count(1)
                .color_attachments(&color).depth_attachment(&depth));
            d.cmd_set_viewport(cmd, 0, &viewport);
            d.cmd_set_scissor(cmd, 0, &[rect]);
            let mut pipe = vk::Pipeline::null();
            let mut layout = vk::PipelineLayout::null();
            let mut material = NONE;
            let mut lightmap = vk::DescriptorSet::null();
            let mut raster = None;
            let mut prev_mesh = None;
            let mut prev_push = None;
            for dr in self.draws.iter().take_while(|d| !blended(d.key.blend)) {
                let Some(push) = &frame.objects[dr.instance as usize] else { continue; };
                let k = &dr.key;
                let mut stretch = push.stretch != 0.0;
                let mut next_layout = p.layout;
                let mut next_pipe = vk::Pipeline::null();
                if stretch && k.blend == 1 {
                    if k.shader != crate::store::NO_SHADER {
                        let key = SceneKey { velocity: true, depth_read_only: true, masks: false,
                            ..Self::scene_key(k, self.dyn_cull) };
                        if let Some(masked) = self.store.pipe_lookup(crate::store::AnyKeyRef::Scene(key)) {
                            if let Ok(masked_layout) = self.store.velocity_layout(self.store.ntex_of(k.shader)) {
                                next_pipe = masked;
                                next_layout = masked_layout;
                            }
                        } else {
                            self.store.want_scene_pipe(key);
                        }
                    }
                    // Until the cutout shader is ready, draw the mesh without stretch so scene depth still masks the holes.
                    stretch = next_pipe != vk::Pipeline::null();
                }
                if next_pipe == vk::Pipeline::null() {
                    let cull = if self.dyn_cull { 0 } else { usize::from(k.two_sided) | usize::from(k.mirrored) << 1 };
                    next_pipe = p.pipes[(usize::from(k.skin) * 2 + usize::from(stretch)) * p.culls + cull];
                }
                if pipe != next_pipe {
                    d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, next_pipe);
                    pipe = next_pipe;
                }
                if layout != next_layout {
                    layout = next_layout;
                    d.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, layout, 0, &[set0], &[]);
                    material = NONE;
                    lightmap = vk::DescriptorSet::null();
                }
                if stretch && k.blend == 1 && (material != dr.mat || lightmap != dr.lm) {
                    d.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, layout, 1,
                        &[dr.lm, self.materials[dr.mat as usize].set], &[]);
                    material = dr.mat;
                    lightmap = dr.lm;
                }
                if self.dyn_cull && raster != Some((k.two_sided, k.mirrored)) {
                    d.cmd_set_cull_mode(cmd, cull_mode(k.two_sided));
                    d.cmd_set_front_face(cmd, front_face(k.mirrored));
                    raster = Some((k.two_sided, k.mirrored));
                }
                let key = (k.skin, dr.mesh);
                if prev_mesh != Some(key) {
                    let m = if key.0 { &self.skin_meshes[key.1 as usize] } else { &self.meshes[key.1 as usize] };
                    d.cmd_bind_vertex_buffers(cmd, 0, &[m.vbuf.buffer], &[0]);
                    d.cmd_bind_index_buffer(cmd, m.ibuf.buffer, 0, vk::IndexType::UINT32);
                    prev_mesh = Some(key);
                }
                if prev_push != Some((dr.instance, stretch)) {
                    let mut push = *push;
                    if !stretch { push.stretch = 0.0; }
                    d.cmd_push_constants(cmd, layout, vk::ShaderStageFlags::VERTEX, 0, bytemuck::bytes_of(&push));
                    prev_push = Some((dr.instance, stretch));
                }
                d.cmd_draw_indexed(cmd, dr.index_count, 1, dr.first_index, 0, dr.instance);
                count += 1;
            }
            d.cmd_end_rendering(cmd);
        }
        count
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn view(seq: u32, time: f32) -> View {
        let mut vp = IDENTITY;
        vp[12] = -time * 0.6;
        View { seq, time, world_time: time, scene: 1, state: 1, eye: [time * 10., 0., 0.],
            axes: [[1., 0., 0.], [0., 1., 0.], [0., 0., 1.]], vp, settings: [0.3, 0.5, 128., 10_000.],
            stretch: false, enhanced: false }
    }

    fn rect() -> vk::Rect2D {
        vk::Rect2D { offset: vk::Offset2D::default(), extent: vk::Extent2D { width: 1280, height: 720 } }
    }

    fn close(a: f32, b: f32) {
        assert!((a - b).abs() < 1e-6, "{a} vs {b}");
    }

    #[test]
    fn shutter_uses_the_pose_interval_at_30_through_120_hz() {
        for skin in [false, true] {
            let key = Key { attachment: 1, mesh: 1, skin };
            for dt in [1. / 30., 1. / 60., 1. / 90., 1. / 120., 0.021] {
                let mut motion = MotionBlur::default();
                let mut pose = Pose { transform: IDENTITY, scale: 0.5, bounds: ([0.; 3], 5.), ..Default::default() };
                assert!(motion.frame(Some(view(1, 0.)), rect(), &[Some((key, pose))], &[], 1).is_none());
                pose.transform[12] = dt;
                let mut next = view(2, dt);
                let full = motion.frame(Some(next), rect(), &[Some((key, pose))], &[], 2).unwrap();
                assert_eq!(full.objects[0].unwrap().stretch, 0.0);
                next.stretch = true;
                let frame = motion.frame(Some(next), rect(), &[Some((key, pose))], &[], 3).unwrap();
                let camera_displacement = frame.post[3][0] * frame.post[4][0];
                close(camera_displacement, 0.6 * 0.15 / 30.);
                let push = frame.objects[0].unwrap();
                let input = if skin { dt } else { 0.0 };
                let previous_x = push.world_previous[0][0] * input + push.world_previous[0][3];
                close(previous_x, 0.0);
                close((dt - previous_x) * push.stretch, 1.6 * 0.3 / 30.);
                close((dt - dt * 0.6 - (input + push.project_previous[12])) * push.velocity_scale[0], 0.16);
            }
        }
    }

    #[test]
    fn redraws_keep_the_shutter_and_cuts_start_a_new_history() {
        let key = Key { attachment: 1, mesh: 1, skin: true };
        let hero = Some((key, Pose { transform: IDENTITY, scale: 0., bounds: ([0.; 3], 5.), ..Default::default() }));
        let mut motion = MotionBlur::default();
        let a = rect();
        let b = vk::Rect2D { offset: vk::Offset2D { x: 0, y: 720 }, ..a };
        assert!(motion.frame(Some(view(1, 0.)), a, &[hero], &[], 1).is_none());
        let old = motion.frame(Some(view(2, 0.02)), a, &[hero], &[], 2).unwrap();
        assert_eq!(old.objects[0].unwrap().velocity_scale, [0.; 2]);
        assert!(motion.frame(Some(view(2, 0.02)), b, &[hero], &[], 2).is_none());
        let redraw = motion.frame(Some(view(2, 0.02)), a, &[hero], &[], 3).unwrap();
        assert_eq!(old.post, redraw.post);
        let mut cut = view(3, 0.04);
        cut.scene += 1;
        assert!(motion.frame(Some(cut), a, &[hero], &[], 4).is_none());
        assert!(motion.frame(None, a, &[], &[], 5).is_none());
        assert!(motion.frame(Some(view(4, 0.06)), a, &[hero], &[], 6).is_none());
    }

    #[test]
    fn enhanced_uses_bone_motion_at_a_fixed_shutter_and_ignores_the_view_delta() {
        for dt in [1. / 30., 1. / 60., 1. / 90., 1. / 120.] {
            let mut motion = MotionBlur::default();
            let key = Key { attachment: 1, mesh: 1, skin: true };
            let pose = Pose { transform: IDENTITY, scale: 0.0, bounds: ([0.; 3], 5.), bones: [0, 1],
                ..Default::default() };
            let objects = [Some((key, pose))];
            let a = View { enhanced: true, ..view(1, 0.) };
            let b = View { enhanced: true, ..view(2, dt) };
            assert!(motion.frame(Some(a), rect(), &objects, &[IDENTITY], 1).is_none());
            assert!(motion.frame(Some(b), rect(), &objects, &[IDENTITY], 2).is_none());
            let mut bone = IDENTITY;
            bone[12] = dt;
            let c = View { enhanced: true, ..view(3, dt * 2.) };
            let frame = motion.frame(Some(c), rect(), &objects, &[bone], 3).unwrap();
            let push = frame.objects[0].unwrap();
            assert_eq!(push.project_previous, c.vp);
            assert_eq!(frame.previous_bones, [IDENTITY]);
            assert_eq!(push.previous_pose - 2, 1);
            close(dt * push.velocity_scale[0] * frame.post[4][1], 0.5 / 240.);
        }
    }

    #[test]
    fn velocity_shader_compiles() {
        let source = VELOCITY_WGSL.replace("{{VELOCITY_COMMON}}", VELOCITY_VERTEX);
        shaders::spirv_caps(&source, naga::valid::Capabilities::IMMEDIATES).unwrap();
        let c = matdef::codegen::compile(&Default::default(), &[]);
        let flags = matdef::shader::ShaderFlags::new(true, false, false, 333);
        let source = shaders::scene_source_ab(&c, flags, false, false)
            + VELOCITY_VERTEX + include_str!("../velocity_masked.wgsl");
        shaders::spirv_caps(&source, naga::valid::Capabilities::IMMEDIATES).unwrap();
    }
}
