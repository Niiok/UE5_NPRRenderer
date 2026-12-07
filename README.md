# NPR Renderer Plugin

**A Non-Photorealistic Rendering plugin for Unreal Engine**
    
![sample](Docs/sample.png)

## Overview

NPR Renderer processes direct lighting with NPR-specific deferred per-light passes. It uses the GBuffer and the scene's visible lights to composite toon shading, shadow color, sky ambient lighting, reflection captures, and screen-space reflections into `SceneColor`.

The engine's `RenderLights()` pass does not run; the plugin renders each visible light directly. No engine-source modifications are required.

## Rendering Pipeline

1. `SetupViewFamily()` disables the engine's deferred direct lighting.
2. The `PostRenderBasePassDeferred` hook receives the GBuffer and scene textures.
3. Renderable directional, point, spot, and rect lights are collected from the scene.
4. An NPR deferred light pass runs for each light, additively accumulates direct lighting into `SceneColor`, and writes its lighting result to `ShadowMask`.
5. `NPRShadowPixelShader` additively composites the NPR shadow color into `SceneColor` using the accumulated `ShadowMask`.
6. An NPR sky/reflection pass handles the Sky Light, reflection captures, and SSR (see [Reflections](#reflections)).

## Direct Lighting

Direct lighting uses a deferred light shader with `FDeferredLightData` and `DeferredLightUniforms`. Shader permutations account for light shape, shadow type, rect-light source textures, and shadow quality. The shader includes the engine's deferred light shader (`DeferredLightPixelShaders.usf`) and follows it at runtime, as its ubershader does: lighting channels, contact shadows, IES profiles, and for directional lights per-pixel atmosphere transmittance and cloud shadows. Light functions do not apply: the engine applies them through its light function atlas or its screen shadow mask, both out of a view extension's reach (UE 5.8).

| Light type | Rendering |
| --- | --- |
| Directional Light | Fullscreen deferred pass with up to four CSM cascades, faded and filtered as the engine's shadow projection does. As in the engine's forward shading, the view renders at most four: a light with more splits its shadow distance into four |
| Point Light | Light-volume deferred pass with one-pass cubemap shadows |
| Spot Light | Light-volume deferred pass with 2D shadows |
| Rect Light | Light-volume deferred pass with source textures and one-pass cubemap shadows (the engine renders rect light shadows as cubemaps) |

The toon diffuse is normalized as the engine's Lambert (`DiffuseColor / π`) for every light type, so the lit band of an NPR surface matches a PBR surface at N·L = 1 under the same light.

The passes use the engine's depth bounds test (`r.AllowDepthBoundsTest`): light-volume passes reject the pixels outside the light's depth range, and the fullscreen passes (directional lights, shadow color, sky) reject the sky as the engine's reflection pass does, before the pixel shader reads the GBuffer. The light pass looks shadows up itself, so only where the lighting reads them: not outside a local light's range, and not on NPR pixels with a shadow threshold of 0. Shadows fade with the engine's per-view shadow fade; a shadow that has faded out renders its light unshadowed.

### Lighting Channels

When the view has primitives outside the default lighting channel, the engine's shader copies the lighting channels out of the scene stencil before the light passes. Nanite primitives are lit as the default channel: the engine reads their channels from the Nanite shading mask, which the base pass hook cannot reach.

### PSO Precaching

Graphics PSOs for the light, shadow, and sky passes are precached at startup for the current configuration: the shadow quality of `r.ShadowQuality`. Other shadow qualities compile when first used.

## Shadow Compositing

Each NPR light pass evaluates its per-light shadow data and writes a lighting mask to `ShadowMask`. The mask is cleared to `0` at the beginning of the frame and uses max blending across all light passes: `0` represents fully shadowed, while a value near `1` means that at least one light illuminates the pixel.

After all light passes complete, `NPRShadowPixelShader` runs as a fullscreen pass. It point-loads the mask and the NPR shadow color from `GBufferD.rgb`, then outputs:

```text
ShadowColor * (1 - ShadowMask)
```

The fullscreen shadow pass uses additive blending, so this output is added to `SceneColor`. Fully lit pixels do not add a shadow color.

## Directional Shadows

CSM filtering follows the engine's deferred shadow projection: the same PCF kernel, transition scale and receiver bias (`r.Shadow.CSMReceiverBias`), and the same cascade fade regions (blend into the next cascade, fade out at the end of the last one). Cascade selection and the translated world → shadow matrices follow the engine's forward CSM.

### Normal Offset

CSM lookups are moved along the surface normal by the smallest distance that keeps the PCF kernel behind the receiver. This removes the per-facet self-shadow stripes that curved meshes get at grazing light angles, where the engine's slope bias is clamped (or, for Nanite casters, absent). `r.NPR.Shadow.NormalOffsetScale` controls it (`0` = engine behaviour, `1` = default). See [Docs/CSM_Normal_Offset.md](Docs/CSM_Normal_Offset.md).

## Sky Light

The NPR sky/reflection pass replaces the engine's sky lighting on opaque surfaces: the engine applies a movable sky light to them in its reflection pass, which does not run under NPR. The `SkyLighting` show flag stays on, so the real-time sky capture runs and translucency, height fog, local fog volumes and volumetric fog keep the engine's sky terms. A stationary sky light (with `r.SupportStationarySkylight`) is applied in the opaque base pass instead, whose shaders have the sky only when static lighting is allowed (`r.AllowStaticLighting`) or `r.SupportAllShaderPermutations` is on. There it would light the NPR shadow color as subsurface color, so the view's `SkylightScale` is set to black, which removes every engine sky term, those of translucency and fog included: in such projects use a movable sky light. The pass reads the sky light's cubemap and SH and tints them as the engine's `View.SkyLightColor`, including the real-time capture's pre-exposure.

NPR pixels get the sky SH as an ambient without a toon band or occlusion. `r.NPR.Sky.AmbientDirectionality` sets how much it depends on the normal: `0` (default) is the sky's mean irradiance for every normal, `1` the engine's per-normal sky diffuse. Other shading models get the engine's sky diffuse.

NPR surfaces take no baked lighting. The engine's base pass adds lightmap and volumetric lightmap lighting (static lights, a static sky light, indirect bounce) to the scene color times the diffuse color plus the subsurface color, which on NPR surfaces is the NPR shadow color. The engine drops it under Lumen GI, which NPR turns off, and a view extension cannot drop it alone: its scale is the post-process indirect lighting intensity, which also scales reflection captures (UE 5.8). In a project with static lighting allowed, light NPR surfaces with movable lights and leave the lighting unbuilt (World Settings > Force No Precomputed Lighting).

There is no screen-space ambient occlusion. The engine computes SSAO after the base pass, so it comes after the NPR passes, and only the engine's own lighting passes read it; the plugin turns it off (the view's AO intensity is set to 0). Sky diffuse and reflections on other shading models are occluded by the material's AO only.

## Reflections

The engine's reflection pass does not run while NPR is on (it shares the deferred lighting gate), so the NPR sky/reflection pass is the view's only reflection pass. Reflection captures and the Sky Light cubemap reflect on every lit pixel, blurred by roughness and weighted by the environment BRDF, as in the engine's reflection environment; clear coat reflects in two layers.

Screen-space reflections are traced by the engine's SSR shader (`ScreenSpaceReflections` in `SSRTReflections.usf`) inside the sky pass and blended over the captures and sky as the engine blends them, with the engine's SSR settings:

- SSR runs only where the engine would trace it: the `ScreenSpaceReflections` show flag, a reflection method other than None (`r.ReflectionMethod`), `r.SSR.Quality` above 0, and a post-process SSR intensity of at least 1.
- Only surfaces smoother than the post-process **Max Roughness** reflect the scene: fully up to half of it, fading to nothing at it. Below SSR quality High (the lower of the post-process SSR quality and `r.SSR.Quality`) both points are halved. At the defaults (quality Medium, Max Roughness 0.6), roughness up to 0.15 reflects fully and 0.3 or more does not reflect the scene. Clear coat uses its top layer's roughness.
- The post-process **SSR Intensity** scales the reflection.
- The trace follows the SSR quality: Low and Medium trace one mirror ray, High and Epic several rays on the GGX lobe. Each quality is a permutation of the sky pass. Pipeline states are precached for no SSR and for the qualities `r.SSR.Quality` allows.

Hits read what the engine's SSR reads: the previous frame's SSR Input post-process output or its TSR/TAA history, reprojected by velocity. Without a history (temporal anti-aliasing off) they read a copy of the current frame's lit scene color from before the sky pass. Unlike the engine, `r.SSR.HalfResSceneColor` is not followed (the full-resolution history is read), and there is no SSR temporal pass: with TSR or TAA the engine has none either, while with temporal anti-aliasing off the engine adds one and the plugin's SSR stays noisy.

## Translucency

Translucency is lit by the engine. Its translucency lighting volume gets no direct light under NPR: the engine fills the volume as part of its deferred lighting, which NPR turns off, and allocates it inside its renderer, out of a view extension's reach (UE 5.8). So the volumetric lighting modes (`Volumetric NonDirectional`, `Volumetric Directional`, `Volumetric PerVertex NonDirectional`, `Volumetric PerVertex Directional`, `Surface TranslucencyVolume`) get only the sky light. Lit translucency uses `Surface ForwardShading`, which the engine lights per pixel from the forward light grid, with the directional light's CSM.

## Light Grid and Forward Light Data

Direct NPR lighting does not use the Light Grid. Visible lights are collected from the scene and rendered through individual deferred passes.

`ForwardLightStruct` is used only by the NPR sky/reflection pass to provide the reflection-capture culling grid. It is not used as the direct-light list or as deferred light data.

## Available Resources

| Resource | Access |
| --- | --- |
| GBuffer | Scene texture binding |
| Scene depth | Scene texture binding |
| Deferred light data | Per-light `FDeferredLightData` / `DeferredLightUniforms` |
| Visible lights | Scene light collection |
| Shadow data | Per-light shadow information from `FVisibleLightInfo` |
| NPR shadow color | `GBufferD.rgb` |
| Shadow mask | `ShadowMask`, accumulated with max blending across light passes |
| Reflection-capture culling grid | `ForwardLightStruct` in the sky/reflection pass |

## Installation

1. Copy the `NPRRenderer` folder to the project's `Plugins` directory.
2. Generate project files.
3. Enable **NPR Renderer** in **Edit > Plugins** in the Editor.

## Usage

### Material Setup

The plugin generates the `MF_NPR_Encode` material function at `/Game/NPR/MaterialFunctions/MF_NPR_Encode`. It accepts the material's PBR values and NPR shadow controls, then provides encoded outputs for the material's standard inputs.

Create a duplicate of this generated function in a project-owned folder, for example `/Game/Materials/NPR/MF_NPR_Encode_Project`, and use the duplicate in materials. Treat the generated function as disposable: plugin setup can recreate it, which can break existing material-function connections.

In each material, add a **Material Function Call** to the duplicate and connect its outputs to the corresponding material inputs:

| Material-function output | Material input |
| --- | --- |
| `Metallic` | `Metallic` |
| `Specular` | `Specular` |
| `Roughness` | `Roughness` |

The function inputs are `Metallic`, `Specular`, `Roughness`, `NPR_ShadowThreshold`, `NPR_ShadowBrightness`, and `NPR_ShadowSoftness`.

### Blueprint API

```blueprint
Set NPR Enabled (true/false)
Is NPR Enabled -> bool
```

### Console Commands

```text
r.NPR.Toggle
r.NPR.On
r.NPR.Off
```

## Source Layout

```text
NPRRenderer/
├── Shaders/
│   ├── Private/
│   │   ├── NPRLightPixelShader.usf
│   │   ├── NPRShadowPixelShader.usf
│   │   ├── NPRSkyLightPixelShader.usf
│   │   ├── NPRBxDF.ush
│   │   └── NPRShadowUtils.ush
│   └── Public/
│       └── NPREncoding.ush
└── Source/NPRRenderer/
    ├── Public/
    │   ├── NPRRendererModule.h
    │   ├── NPRSceneViewExtension.h
    │   ├── NPRLightRendering.h
    │   ├── NPRLightRenderingUtils.h
    │   ├── NPRBlueprintLibrary.h
    │   ├── NPRMaterialFunctionFactory.h
    │   ├── DeferredLightUniformWrapper.h
    │   ├── ForwardLightUniformWrapper.h
    │   ├── ReflectionCaptureWrapper.h
    │   └── ReflectionUniformWrapper.h
    └── Private/
        ├── NPRRendererModule.cpp
        ├── NPRSceneViewExtension.cpp
        ├── NPRLightRendering.cpp
        ├── NPRLightRenderingUtils.cpp
        ├── NPRBlueprintLibrary.cpp
        ├── NPRMaterialFunctionFactory.cpp
        ├── DeferredLightUniformWrapper.cpp
        ├── ForwardLightUniformWrapper.cpp
        ├── ReflectionCaptureWrapper.cpp
        └── ReflectionUniformWrapper.cpp
```

## License

Copyright (c) 2024. All rights reserved.
