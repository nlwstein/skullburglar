struct Motion {
    previous: mat4x4<f32>,
    world_previous: array<vec4<f32>, 3>,
    velocity_scale: vec2<f32>,
    stretch: f32,
    previous_pose: u32,
};
struct VelocityOut {
    @builtin(position) position: vec4<f32>,
    @location(0) velocity: vec2<f32>,
};
var<immediate> motion: Motion;

fn velocity_vertex(now: vec4<f32>, world: vec3<f32>, normal: vec3<f32>, previous_input: vec4<f32>) -> VelocityOut {
    var o: VelocityOut;
    o.position = now;
    o.velocity = vec2<f32>(0.0);
    var rear = false;
    if (motion.previous_pose == 1u) {
        let last_world = vec3<f32>(dot(motion.world_previous[0], previous_input),
                                   dot(motion.world_previous[1], previous_input),
                                   dot(motion.world_previous[2], previous_input));
        let delta = world.xzy - last_world;
        rear = dot(normal, delta) < 0.0;
        if (rear && motion.stretch != 0.0) {
            o.position = g.view_proj * vec4<f32>(world - delta.xzy * motion.stretch, 1.0);
        }
    }
    // Both retail shaders zero velocity on vertices facing away from the direction of travel. Even with stretch disabled.
    // Skinned VS 57fa67bb4debde07 uses c239.
    // Static VS FD7BB7D010E65026 uses c16.
    if (!rear) {
        let prev = motion.previous * previous_input;
        if (now.w > 0.0001 && prev.w > 0.0001) {
            o.velocity = (now.xy / now.w - prev.xy / prev.w) * motion.velocity_scale;
        }
    }
    if (motion.stretch != 0.0) {
        // 82D1CD70 pulls the stretched mesh toward the camera.
        // With reverse Z, that means adding to depth.
        o.position.z += 0.001 * o.position.w;
    }
    return o;
}

fn encode_velocity(velocity: vec2<f32>) -> vec2<f32> {
    let v = velocity * inverseSqrt(max(1.0, dot(velocity, velocity)));
    return clamp(v * 0.5 + 0.5, vec2<f32>(1.0 / 255.0), vec2<f32>(1.0));
}
