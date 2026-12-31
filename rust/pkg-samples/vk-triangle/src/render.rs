//! The triangle, drawn with Vulkan into a swapchain: the same picture as tools/venus/tri.c.

use alloc::vec::Vec;
use core::fmt;
use meovk::ash::{self, khr, vk};
use meovk::Window;

use crate::shaders::{TRI_FRAG, TRI_VERT};

pub enum Error {
    /// No driver, no device, or not allowed to use it.
    NoGpu(Option<vk::Result>),
    Vulkan(vk::Result),
    Other(&'static str),
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::NoGpu(None) => f.write_str("no usable GPU"),
            Error::NoGpu(Some(r)) => write!(f, "no usable GPU (Vulkan error {})", r.as_raw()),
            Error::Vulkan(r) => write!(f, "Vulkan error {}", r.as_raw()),
            Error::Other(text) => f.write_str(text),
        }
    }
}

impl From<vk::Result> for Error {
    fn from(r: vk::Result) -> Error {
        Error::Vulkan(r)
    }
}

const FORMAT: vk::Format = vk::Format::B8G8R8A8_UNORM;

/// What belongs to one image of the swapchain.
struct Image {
    view: vk::ImageView,
    frame: vk::Framebuffer,
    /// Signalled when the drawing into the image is done; its present waits for it.
    drawn: vk::Semaphore,
}

/// The swapchain of one size of the window.
struct Target {
    size: vk::Extent2D,
    swapchain: vk::SwapchainKHR,
    images: Vec<Image>,
}

/// Lives as long as the program: what it made is given back when the program ends.
pub struct Triangle {
    device: ash::Device,
    surfaces: khr::surface::Instance,
    swapchains: khr::swapchain::Device,
    physical: vk::PhysicalDevice,
    surface: vk::SurfaceKHR,
    mode: vk::PresentModeKHR,
    queue: vk::Queue,
    pass: vk::RenderPass,
    layout: vk::PipelineLayout,
    pipeline: vk::Pipeline,
    cmd: vk::CommandBuffer,
    fence: vk::Fence,
    /// Signalled when the acquired image may be drawn into.
    acquired: vk::Semaphore,
    target: Option<Target>,
}

impl Triangle {
    pub fn new(window: &Window, mode: vk::PresentModeKHR) -> Result<Triangle, Error> {
        let entry = meovk::entry();
        // SAFETY (all of the Vulkan calls below): the arguments are valid for the calls, and what they point to
        // lives until the call returns
        unsafe {
            let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_1);
            let instance = entry
                .create_instance(
                    &vk::InstanceCreateInfo::default()
                        .application_info(&app)
                        .enabled_extension_names(&meovk::INSTANCE_EXTENSIONS),
                    None,
                )
                .map_err(|r| Error::NoGpu(Some(r)))?;
            let devices = instance.enumerate_physical_devices().map_err(|r| Error::NoGpu(Some(r)))?;
            let physical = devices
                .into_iter()
                .find(|&d| instance.get_physical_device_properties(d).device_type != vk::PhysicalDeviceType::CPU)
                .ok_or(Error::NoGpu(None))?;
            let surface = window.surface(instance.handle())?;
            let surfaces = khr::surface::Instance::new(&entry, &instance);
            if !surfaces.get_physical_device_surface_support(physical, 0, surface)? {
                return Err(Error::Other("the GPU cannot show in a window"));
            }
            let priorities = [1.0];
            let queues = [vk::DeviceQueueCreateInfo::default().queue_family_index(0).queue_priorities(&priorities)];
            let extensions = [khr::swapchain::NAME.as_ptr()];
            let device = instance
                .create_device(
                    physical,
                    &vk::DeviceCreateInfo::default().queue_create_infos(&queues).enabled_extension_names(&extensions),
                    None,
                )
                .map_err(|r| Error::NoGpu(Some(r)))?;
            let queue = device.get_device_queue(0, 0);
            let swapchains = khr::swapchain::Device::new(&instance, &device);

            let attachments = [vk::AttachmentDescription::default()
                .format(FORMAT)
                .samples(vk::SampleCountFlags::TYPE_1)
                .load_op(vk::AttachmentLoadOp::CLEAR)
                .store_op(vk::AttachmentStoreOp::STORE)
                .final_layout(vk::ImageLayout::PRESENT_SRC_KHR)];
            let colour = [vk::AttachmentReference::default().layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)];
            let subpasses = [vk::SubpassDescription::default()
                .pipeline_bind_point(vk::PipelineBindPoint::GRAPHICS)
                .color_attachments(&colour)];
            // the image is the program's only when the acquire semaphore says so
            let before = [vk::SubpassDependency::default()
                .src_subpass(vk::SUBPASS_EXTERNAL)
                .src_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
                .dst_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
                .dst_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)];
            let pass = device.create_render_pass(
                &vk::RenderPassCreateInfo::default().attachments(&attachments).subpasses(&subpasses).dependencies(&before),
                None,
            )?;
            let (layout, pipeline) = pipeline(&device, pass)?;

            let pool = device.create_command_pool(
                &vk::CommandPoolCreateInfo::default().flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                None,
            )?;
            let cmd = device.allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default().command_pool(pool).command_buffer_count(1),
            )?[0];
            let fence = device.create_fence(&vk::FenceCreateInfo::default().flags(vk::FenceCreateFlags::SIGNALED), None)?;
            let acquired = device.create_semaphore(&vk::SemaphoreCreateInfo::default(), None)?;
            Ok(Triangle {
                device, surfaces, swapchains, physical, surface, mode, queue, pass, layout, pipeline, cmd, fence,
                acquired, target: None,
            })
        }
    }

    /// A swapchain of the window's size of now, made from the one before it.
    fn target(&self, old: vk::SwapchainKHR) -> Result<Target, Error> {
        let d = &self.device;
        unsafe {
            let caps = self.surfaces.get_physical_device_surface_capabilities(self.physical, self.surface)?;
            let size = caps.current_extent;
            let info = vk::SwapchainCreateInfoKHR::default()
                .surface(self.surface)
                .min_image_count(caps.min_image_count)
                .image_format(FORMAT)
                .image_color_space(vk::ColorSpaceKHR::SRGB_NONLINEAR)
                .image_extent(size)
                .image_array_layers(1)
                .image_usage(vk::ImageUsageFlags::COLOR_ATTACHMENT)
                .pre_transform(caps.current_transform)
                .composite_alpha(vk::CompositeAlphaFlagsKHR::OPAQUE)
                .present_mode(self.mode)
                .clipped(true)
                .old_swapchain(old);
            let swapchain = self.swapchains.create_swapchain(&info, None)?;
            let mut images = Vec::new();
            for image in self.swapchains.get_swapchain_images(swapchain)? {
                let view = d.create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(image)
                        .view_type(vk::ImageViewType::TYPE_2D)
                        .format(FORMAT)
                        .subresource_range(vk::ImageSubresourceRange {
                            aspect_mask: vk::ImageAspectFlags::COLOR,
                            base_mip_level: 0,
                            level_count: 1,
                            base_array_layer: 0,
                            layer_count: 1,
                        }),
                    None,
                )?;
                let views = [view];
                let frame = d.create_framebuffer(
                    &vk::FramebufferCreateInfo::default()
                        .render_pass(self.pass)
                        .attachments(&views)
                        .width(size.width)
                        .height(size.height)
                        .layers(1),
                    None,
                )?;
                let drawn = d.create_semaphore(&vk::SemaphoreCreateInfo::default(), None)?;
                images.push(Image { view, frame, drawn });
            }
            Ok(Target { size, swapchain, images })
        }
    }

    fn drop_target(&self, t: Target) -> Result<(), Error> {
        let d = &self.device;
        unsafe {
            // nothing of the old images may still be in use
            d.device_wait_idle()?;
            for image in &t.images {
                d.destroy_framebuffer(image.frame, None);
                d.destroy_image_view(image.view, None);
                d.destroy_semaphore(image.drawn, None);
            }
            self.swapchains.destroy_swapchain(t.swapchain, None);
        }
        Ok(())
    }

    fn renew(&mut self) -> Result<(), Error> {
        let old = self.target.take();
        let new = self.target(old.as_ref().map_or(vk::SwapchainKHR::null(), |t| t.swapchain));
        if let Some(old) = old {
            self.drop_target(old)?;
        }
        self.target = Some(new?);
        Ok(())
    }

    /// Show the triangle turned by `angle` radians. The size of the window drawn into, or `None` if nothing was
    /// shown because the window changed or went; the next call follows the window.
    pub fn draw(&mut self, angle: f32) -> Result<Option<(u32, u32)>, Error> {
        match self.draw_once(angle) {
            Err(Error::Vulkan(vk::Result::ERROR_OUT_OF_DATE_KHR)) => {
                if let Some(t) = self.target.take() {
                    self.drop_target(t)?;
                }
                Ok(None)
            }
            Err(Error::Vulkan(vk::Result::ERROR_SURFACE_LOST_KHR)) => Ok(None),
            other => other.map(Some),
        }
    }

    fn draw_once(&mut self, angle: f32) -> Result<(u32, u32), Error> {
        if self.target.is_none() {
            self.renew()?;
        }
        let Some(t) = self.target.as_ref() else { return Err(Error::Other("no swapchain")) };
        let d = &self.device;
        let cmd = self.cmd;
        unsafe {
            d.wait_for_fences(&[self.fence], true, 5_000_000_000)?;
            let (index, _) =
                self.swapchains.acquire_next_image(t.swapchain, 5_000_000_000, self.acquired, vk::Fence::null())?;
            let image = &t.images[index as usize];
            d.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default())?;
            let clear = [vk::ClearValue { color: vk::ClearColorValue { float32: [0.08, 0.08, 0.10, 1.0] } }];
            let pass = vk::RenderPassBeginInfo::default()
                .render_pass(self.pass)
                .framebuffer(image.frame)
                .render_area(t.size.into())
                .clear_values(&clear);
            d.cmd_begin_render_pass(cmd, &pass, vk::SubpassContents::INLINE);
            d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, self.pipeline);
            // a square in the middle, so that a window of another shape does not stretch the triangle
            let (width, height) = (t.size.width, t.size.height);
            let side = width.min(height);
            let viewport = vk::Viewport {
                x: ((width - side) / 2) as f32,
                y: ((height - side) / 2) as f32,
                width: side as f32,
                height: side as f32,
                min_depth: 0.0,
                max_depth: 1.0,
            };
            d.cmd_set_viewport(cmd, 0, &[viewport]);
            d.cmd_set_scissor(cmd, 0, &[t.size.into()]);
            d.cmd_push_constants(cmd, self.layout, vk::ShaderStageFlags::VERTEX, 0, &angle.to_ne_bytes());
            d.cmd_draw(cmd, 3, 1, 0, 0);
            d.cmd_end_render_pass(cmd);
            d.end_command_buffer(cmd)?;
            let cmds = [cmd];
            let wait = [self.acquired];
            let stage = [vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT];
            let drawn = [image.drawn];
            let submit = vk::SubmitInfo::default()
                .wait_semaphores(&wait)
                .wait_dst_stage_mask(&stage)
                .command_buffers(&cmds)
                .signal_semaphores(&drawn);
            d.reset_fences(&[self.fence])?;
            d.queue_submit(self.queue, &[submit], self.fence)?;
            let chains = [t.swapchain];
            let indices = [index];
            let present = vk::PresentInfoKHR::default().wait_semaphores(&drawn).swapchains(&chains).image_indices(&indices);
            self.swapchains.queue_present(self.queue, &present)?;
            Ok((width, height))
        }
    }
}

/// The pipeline of tri.vert and tri.frag, with the viewport and scissor set while recording.
///
/// # Safety
/// `pass` must be a render pass of `device`.
unsafe fn pipeline(device: &ash::Device, pass: vk::RenderPass) -> Result<(vk::PipelineLayout, vk::Pipeline), Error> {
    let push = [vk::PushConstantRange::default().stage_flags(vk::ShaderStageFlags::VERTEX).size(4)];
    let layout = device.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().push_constant_ranges(&push), None)?;
    let vertex = device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&TRI_VERT), None)?;
    let fragment = device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&TRI_FRAG), None)?;
    let stages = [
        vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX).module(vertex).name(c"main"),
        vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT).module(fragment).name(c"main"),
    ];
    let vertices = vk::PipelineVertexInputStateCreateInfo::default();
    let assembly = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
    let views = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
    let raster = vk::PipelineRasterizationStateCreateInfo::default().polygon_mode(vk::PolygonMode::FILL).line_width(1.0);
    let samples = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
    let blend_one = [vk::PipelineColorBlendAttachmentState::default().color_write_mask(vk::ColorComponentFlags::RGBA)];
    let blend = vk::PipelineColorBlendStateCreateInfo::default().attachments(&blend_one);
    let changing = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
    let dynamic = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&changing);
    let info = vk::GraphicsPipelineCreateInfo::default()
        .stages(&stages)
        .vertex_input_state(&vertices)
        .input_assembly_state(&assembly)
        .viewport_state(&views)
        .rasterization_state(&raster)
        .multisample_state(&samples)
        .color_blend_state(&blend)
        .dynamic_state(&dynamic)
        .layout(layout)
        .render_pass(pass);
    let made = device.create_graphics_pipelines(vk::PipelineCache::null(), &[info], None).map_err(|(_, r)| r)?;
    Ok((layout, made[0]))
}
