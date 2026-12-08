#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <stdio.h>

enum {
	TARGET_SIDE = 32,
	CHECK_MIN = 8,
	CHECK_MAX = 24
};

struct classic_vertex {
	float position[4];
	float tex_coord[2];
	uint8_t padding[8];
};

_Static_assert(sizeof(struct classic_vertex) == 32, "NanoUniverse classic vertex layout");

/* These buffer layouts and bindings are from the AIR interface for the selected shader pair. */
static int
fail(const char *step, NSError *error)
{
	fprintf(stderr, "nanouniverse_metal_test: %s%s%s\n", step,
		error != nil ? ": " : "",
		error != nil ? error.localizedDescription.UTF8String : "");
	return 1;
}

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		if (device == nil) {
			return fail("Metal returned no device", nil);
		}
		printf("nanouniverse_metal_test: device %s (%s)\n", device.name.UTF8String, object_getClassName(device));

		NSURL *libraryURL = [NSURL fileURLWithPath:@"/redwood/share/NanoUniverse.framework/default.metallib"];
		NSError *error = nil;
		id<MTLLibrary> library = [device newLibraryWithURL:libraryURL error:&error];
		if (library == nil) {
			return fail("could not load NanoUniverse default.metallib", error);
		}
		id<MTLFunction> vertexFunction = [library newFunctionWithName:@"classic_sprite_vsh"];
		id<MTLFunction> fragmentFunction = [library newFunctionWithName:@"classic_sprite_fsh"];
		if (vertexFunction == nil || fragmentFunction == nil) {
			return fail("classic_sprite shader functions are missing", nil);
		}

		MTLRenderPipelineDescriptor *pipelineDescriptor = [[MTLRenderPipelineDescriptor alloc] init];
		pipelineDescriptor.label = @"NanoUniverse classic_sprite integration test";
		pipelineDescriptor.vertexFunction = vertexFunction;
		pipelineDescriptor.fragmentFunction = fragmentFunction;
		pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&error];
		if (pipeline == nil) {
			return fail("could not compile classic_sprite render pipeline", error);
		}

		const struct classic_vertex vertices[6] = {
			{{-1.0f, -1.0f, 0.0f, 1.0f}, {0.0f, 0.0f}, {0}},
			{{ 1.0f, -1.0f, 0.0f, 1.0f}, {1.0f, 0.0f}, {0}},
			{{ 1.0f,  1.0f, 0.0f, 1.0f}, {1.0f, 1.0f}, {0}},
			{{-1.0f, -1.0f, 0.0f, 1.0f}, {0.0f, 0.0f}, {0}},
			{{ 1.0f,  1.0f, 0.0f, 1.0f}, {1.0f, 1.0f}, {0}},
			{{-1.0f,  1.0f, 0.0f, 1.0f}, {0.0f, 1.0f}, {0}}
		};
		float vertexUniforms[20] = {0};
		vertexUniforms[0] = vertexUniforms[5] = vertexUniforms[10] = vertexUniforms[15] = 1.0f;
		vertexUniforms[18] = vertexUniforms[19] = 1.0f;
		const float opacity = 1.0f;
		id<MTLBuffer> geometry = [device newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
		id<MTLBuffer> vertexConstants = [device newBufferWithBytes:vertexUniforms length:sizeof(vertexUniforms)
								 options:MTLResourceStorageModeShared];
		id<MTLBuffer> fragmentConstants = [device newBufferWithBytes:&opacity length:sizeof(opacity)
								 options:MTLResourceStorageModeShared];
		if (geometry == nil || vertexConstants == nil || fragmentConstants == nil) {
			return fail("could not allocate shader buffers", nil);
		}

		MTLTextureDescriptor *sourceDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
														width:1 height:1 mipmapped:NO];
		sourceDescriptor.usage = MTLTextureUsageShaderRead;
		sourceDescriptor.storageMode = MTLStorageModeShared;
		id<MTLTexture> source = [device newTextureWithDescriptor:sourceDescriptor];
		if (source == nil) {
			return fail("could not allocate the source texture", nil);
		}
		const uint32_t green = 0xff00ff00;
		[source replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&green bytesPerRow:sizeof(green)];

		MTLTextureDescriptor *targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
														width:TARGET_SIDE height:TARGET_SIDE mipmapped:NO];
		targetDescriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		targetDescriptor.storageMode = MTLStorageModeShared;
		id<MTLTexture> target = [device newTextureWithDescriptor:targetDescriptor];
		id<MTLCommandQueue> queue = [device newCommandQueue];
		if (target == nil || queue == nil) {
			return fail("could not allocate the render target or command queue", nil);
		}

		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = target;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
		id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
		id<MTLRenderCommandEncoder> encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
		if (encoder == nil) {
			return fail("could not create a render encoder", nil);
		}
		[encoder setRenderPipelineState:pipeline];
		[encoder setVertexBuffer:geometry offset:0 atIndex:0];
		[encoder setVertexBuffer:vertexConstants offset:0 atIndex:1];
		[encoder setFragmentBuffer:fragmentConstants offset:0 atIndex:0];
		[encoder setFragmentTexture:source atIndex:0];
		[encoder setViewport:(MTLViewport){0.0, 0.0, TARGET_SIDE, TARGET_SIDE, 0.0, 1.0}];
		[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
		[encoder endEncoding];
		[commandBuffer commit];
		[commandBuffer waitUntilCompleted];
		if (commandBuffer.status != MTLCommandBufferStatusCompleted) {
			return fail("GPU command buffer did not complete", commandBuffer.error);
		}

		uint32_t pixels[TARGET_SIDE * TARGET_SIDE];
		[target getBytes:pixels bytesPerRow:TARGET_SIDE * sizeof(uint32_t)
		      fromRegion:MTLRegionMake2D(0, 0, TARGET_SIDE, TARGET_SIDE) mipmapLevel:0];
		unsigned greenPixels = 0;
		for (unsigned y = CHECK_MIN; y < CHECK_MAX; y++) {
			for (unsigned x = CHECK_MIN; x < CHECK_MAX; x++) {
				greenPixels += pixels[y * TARGET_SIDE + x] == green;
			}
		}
		const unsigned checked = (CHECK_MAX - CHECK_MIN) * (CHECK_MAX - CHECK_MIN);
		printf("nanouniverse_metal_test: classic_sprite_vsh + classic_sprite_fsh drew %u/%u green pixels\n",
		       greenPixels, checked);
		if (greenPixels != checked) {
			return fail("NanoUniverse render output did not match the source texture", nil);
		}
		printf("nanouniverse_metal_test: PASS\n");
	}
	return 0;
}
