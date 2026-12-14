use super::*;
use crate::store::{AnyKeyRef, DISTORTION_FORMAT};

/// The launcher's "Distortion" setting (`n1_set_distortion`, called once before the renderer starts). It is the whole
/// switch: off also turns scene-color (DestColor) materials off, as `BOTS_N1_DISTORTION=0 BOTS_N1_DEST_COLOR=0` does.
static SETTING: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(true);

/// Apply the setting. Must run before any material is compiled or pipeline is built (the host calls it before `n1_create`).
pub(crate) fn set_setting(on: bool) {
    SETTING.store(on, std::sync::atomic::Ordering::Relaxed);
    assetdb::set_dest_color_setting(on);
    scenefmt::particles::matprog::set_dest_setting(on);
}

/// The launcher setting is on and `BOTS_N1_DISTORTION` is not 0.
pub(crate) fn enabled() -> bool {
    static ENV: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    SETTING.load(std::sync::atomic::Ordering::Relaxed)
        && *ENV.get_or_init(|| std::env::var("BOTS_N1_DISTORTION").map_or(true, |v| v != "0"))
}

/// What the cache keys must know: the setting alone (the environment variables are fingerprinted already).
pub(crate) fn setting_on() -> bool {
    SETTING.load(std::sync::atomic::Ordering::Relaxed)
}

pub(super) struct Bounds {
    vp: [f32; 16],
    spread: [f32; 4],
    edge_pad: [f32; 2],
    min: [f32; 2],
    max: [f32; 2],
}

impl Bounds {
    pub(super) fn new(view_proj: &[f32; 16], w: u32, h: u32) -> Self {
        let vp = swz_vp(view_proj);
        let spread = std::array::from_fn(|j| (vp[j].powi(2) + vp[j + 4].powi(2) + vp[j + 8].powi(2)).sqrt());
        let edge_pad = [2.0 / w as f32, 2.0 / h as f32];
        Self { vp, spread, edge_pad, min: [1.0; 2], max: [-1.0; 2] }
    }

    fn full(&mut self) {
        self.min = [-1.0; 2];
        self.max = [1.0; 2];
    }

    pub(super) fn add_sphere(&mut self, xyz: [f32; 3], radius: f32) {
        if self.min == [-1.0; 2] && self.max == [1.0; 2] {
            return;
        }
        let v = self.vp;
        let dot = |j: usize| xyz[0] * v[j] + xyz[1] * v[j + 4] + xyz[2] * v[j + 8] + v[j + 12];
        let w = dot(3);
        let rw = radius * self.spread[3];
        if w + rw <= 0.0 {
            return;
        }
        // Keep near-plane intersections conservative. Dividing an interval that straddles w = 0 is unbounded.
        if !w.is_finite() || w <= rw + 0.001 {
            self.full();
            return;
        }
        let mut min = [f32::INFINITY; 2];
        let mut max = [f32::NEG_INFINITY; 2];
        for j in 0..2 {
            let center = if j == 0 { dot(j) } else { -dot(j) };
            let r = radius * self.spread[j];
            for edge in [center - r, center + r] {
                for w in [w - rw, w + rw] {
                    let p = edge / w;
                    min[j] = min[j].min(p);
                    max[j] = max[j].max(p);
                }
            }
        }
        self.union(min, max);
    }

    // Particle meshes use the uploaded instance matrix, including scale and rotation. Bound the
    // projected corners of its local box. A box crossing w = 0 still needs the full-view fallback.
    pub(super) fn add_mesh(&mut self, row: &[f32], corners: &[[f32; 3]; 8]) {
        let mut min = [f32::INFINITY; 2];
        let mut max = [f32::NEG_INFINITY; 2];
        let mut front = false;
        let mut behind = false;
        for &[x, y, z] in corners {
            let world: [f32; 4] = std::array::from_fn(|j| row[j] * x + row[j + 4] * y + row[j + 8] * z + row[j + 12]);
            let clip = |j: usize| (0..4).map(|k| self.vp[j + 4 * k] * world[k]).sum::<f32>();
            let w = clip(3);
            if !w.is_finite() {
                self.full();
                return;
            }
            if w <= 0.0 {
                behind = true;
                continue;
            }
            if w <= 0.001 {
                self.full();
                return;
            }
            front = true;
            for (j, p) in [clip(0) / w, -clip(1) / w].into_iter().enumerate() {
                min[j] = min[j].min(p);
                max[j] = max[j].max(p);
            }
        }
        if !front {
            return;
        }
        if behind {
            self.full();
        } else {
            self.union(min, max);
        }
    }

    fn union(&mut self, min: [f32; 2], max: [f32; 2]) {
        // Reject an offscreen draw before clamping it to a screen edge. Leave room for the Xenos
        // raster origin so geometry grazing the viewport can still affect the first or last pixel.
        if (0..2).any(|j| min[j] > 1.0 + self.edge_pad[j] || max[j] < -1.0 - self.edge_pad[j]) {
            return;
        }
        for j in 0..2 {
            self.min[j] = self.min[j].min(min[j].clamp(-1.0, 1.0));
            self.max[j] = self.max[j].max(max[j].clamp(-1.0, 1.0));
        }
    }

    pub(super) fn rect(&self, w: u32, h: u32) -> Option<vk::Rect2D> {
        if self.min[0] > self.max[0] || self.min[1] > self.max[1] {
            return None;
        }
        // Allow for the 1x Xenos raster origin, edge rounding, and the last covered pixel.
        let lo = |j: usize, size: u32| (((self.min[j] + 1.0) * 0.5 * size as f32).floor() as i32 - 2).max(0);
        let hi = |j: usize, size: u32| (((self.max[j] + 1.0) * 0.5 * size as f32).ceil() as i32 + 2).min(size as i32);
        let (x, y) = (lo(0, w), lo(1, h));
        Some(vk::Rect2D {
            offset: vk::Offset2D { x, y },
            extent: vk::Extent2D { width: (hi(0, w) - x) as u32, height: (hi(1, h) - y) as u32 },
        })
    }
}

impl Renderer {
    pub(super) fn resolve_distortion_pipes(&mut self, bounds: &mut Bounds) -> bool {
        let mut ready = false;
        for dr in &self.draws {
            if !self.materials[dr.mat as usize].distortion {
                continue;
            }
            let key = Self::distortion_key(&dr.key, self.dyn_cull);
            if !self.ready.contains_key(&key) {
                if let Some(pipe) = self.store.pipe_lookup(AnyKeyRef::Scene(key)) {
                    self.ready.insert(key, pipe);
                } else {
                    if self.miss_logged.insert(key) {
                        self.store.want_scene_pipe(key);
                    }
                    continue;
                }
            }
            let (center, radius) = self.spheres[dr.instance as usize];
            bounds.add_sphere(center, radius);
            ready = true;
        }
        ready
    }

    pub(super) fn prepare_distortion(&mut self, si: usize, w: u32, h: u32) -> Result<(vk::Pipeline, vk::DescriptorSet)> {
        if self.distortion.is_none() {
            // The shipped distortion pass aliases its light attenuation target.
            // We only allocate offsets when a material needs them.
            self.distortion = Some(self.rt(DISTORTION_FORMAT, w, h, false, "n1 distortion offsets")?);
        }
        let pipe = self.post_pipe("fs_distortion_apply", HDR_FORMAT)?;
        if self.slots[si].distortion_set == vk::DescriptorSet::null() {
            self.slots[si].distortion_set = self.alloc_set(self.post_layout)?;
        }
        let set = self.slots[si].distortion_set;
        let sampler = [vk::DescriptorImageInfo::default().sampler(self.post_sampler)];
        let image = |rt: &Rt| {
            [vk::DescriptorImageInfo::default().image_view(rt.view).image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)]
        };
        let scene = image(self.destc.as_ref().unwrap());
        let offsets = image(self.distortion.as_ref().unwrap());
        let writes = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(1)
                .descriptor_type(vk::DescriptorType::SAMPLER).image_info(&sampler),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(2)
                .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&scene),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(3)
                .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&offsets),
        ];
        unsafe { self.device.update_descriptor_sets(&writes, &[]) };
        Ok((pipe, set))
    }

    // Distortion saves the scene before translucency and DestColor reads it afterwards.
    // Reuse the same image for the second copy when there are translucent readers.
    pub(super) fn copy_scene_color(&self, cmd: vk::CommandBuffer, distortion_rect: Option<vk::Rect2D>) {
        let hdr = self.hdr.as_ref().unwrap();
        let copy = self.destc.as_ref().unwrap();
        let (offset, extent) = if let Some(r) = distortion_rect {
            // RGBA8 can move a fetch by at most 1/4 of the view.
            // Include bilinear neighbors.
            let pad_x = hdr.width.div_ceil(4) as i32 + 1;
            let pad_y = hdr.height.div_ceil(4) as i32 + 1;
            let x = (r.offset.x - pad_x).max(0);
            let y = (r.offset.y - pad_y).max(0);
            let right = (r.offset.x + r.extent.width as i32 + pad_x).min(hdr.width as i32);
            let bottom = (r.offset.y + r.extent.height as i32 + pad_y).min(hdr.height as i32);
            (vk::Offset3D { x, y, z: 0 }, vk::Extent3D { width: (right - x) as u32, height: (bottom - y) as u32, depth: 1 })
        } else {
            (vk::Offset3D::default(), vk::Extent3D { width: hdr.width, height: hdr.height, depth: 1 })
        };
        let color = vk::ImageAspectFlags::COLOR;
        let att = vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL;
        let read = vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
        let src = vk::ImageLayout::TRANSFER_SRC_OPTIMAL;
        let dst = vk::ImageLayout::TRANSFER_DST_OPTIMAL;
        let xfer = vk::PipelineStageFlags::TRANSFER;
        let cao = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT;
        let frag = vk::PipelineStageFlags::FRAGMENT_SHADER;
        let ca_write = vk::AccessFlags::COLOR_ATTACHMENT_WRITE;
        let ca_rw = ca_write | vk::AccessFlags::COLOR_ATTACHMENT_READ;
        let tx_read = vk::AccessFlags::TRANSFER_READ;
        let tx_write = vk::AccessFlags::TRANSFER_WRITE;
        let shader_read = vk::AccessFlags::SHADER_READ;
        let layers = vk::ImageSubresourceLayers::default().aspect_mask(color).layer_count(1);
        unsafe {
            self.device.cmd_pipeline_barrier(cmd, cao | frag, xfer, vk::DependencyFlags::empty(), &[], &[], &[
                layout_barrier(hdr.image, color, att, src, ca_write, tx_read),
                layout_barrier(copy.image, color, vk::ImageLayout::UNDEFINED, dst, shader_read, tx_write),
            ]);
            self.device.cmd_copy_image(cmd, hdr.image, src, copy.image, dst, &[vk::ImageCopy::default()
                .src_subresource(layers).dst_subresource(layers)
                .src_offset(offset).dst_offset(offset).extent(extent)]);
            self.device.cmd_pipeline_barrier(cmd, xfer, cao | frag, vk::DependencyFlags::empty(), &[], &[], &[
                layout_barrier(hdr.image, color, src, att, tx_read, ca_rw),
                layout_barrier(copy.image, color, dst, read, tx_write, shader_read),
            ]);
        }
    }
}
