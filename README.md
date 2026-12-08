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
4. An NPR deferred light pass runs for each light, additively accumulates direct lighting into `SceneColor`, and writes how lit each pixel is to `ShadowMask`.
5. An NPR sky/reflection pass handles the Sky Light, reflection captures, and SSR (see [Reflections](#reflections)), and gives NPR pixels the shadow tint and no reflection where `ShadowMask` has no light (see [Shadow Tint](#shadow-tint)).

## Direct Lighting

Direct lighting uses a deferred light shader with `FDeferredLightData` and `DeferredLightUniforms`. Shader permutations account for light shape, shadow type, rect-light source textures, and shadow quality. The shader includes the engine's deferred light shader (`DeferredLightPixelShaders.usf`) and follows it at runtime, as its ubershader does: lighting channels, contact shadows, IES profiles, and for directional lights per-pixel atmosphere transmittance and cloud shadows. Light functions do not apply: the engine applies them through its light function atlas or its screen shadow mask, both out of a view extension's reach (UE 5.8).

| Light type | Rendering |
| --- | --- |
| Directional Light | Fullscreen deferred pass with up to four CSM cascades, faded and filtered as the engine's shadow projection does. As in the engine's forward shading, the view renders at most four: a light with more splits its shadow distance into four |
| Point Light | Light-volume deferred pass with one-pass cubemap shadows |
| Spot Light | Light-volume deferred pass with 2D shadows |
| Rect Light | Light-volume deferred pass with source textures and one-pass cubemap shadows (the engine renders rect light shadows as cubemaps) |

The toon diffuse is normalized as the engine's Lambert (`DiffuseColor / π`) for every light type, so the lit band of an NPR surface matches a PBR surface at N·L = 1 under the same light.

The passes use the engine's depth bounds test (`r.AllowDepthBoundsTest`): light-volume passes reject the pixels outside the light's depth range, and the fullscreen passes (directional lights, sky) reject the sky as the engine's reflection pass does, before the pixel shader reads the GBuffer. The light pass looks shadows up itself, so only where the lighting reads them: not outside a local light's range, and not on NPR pixels with a shadow threshold of 0. Shadows fade with the engine's per-view shadow fade; a shadow that has faded out renders its light unshadowed.

### Lighting Channels

When the view has primitives outside the default lighting channel, the engine's shader copies the lighting channels out of the scene stencil before the light passes. Nanite primitives are lit as the default channel: the engine reads their channels from the Nanite shading mask, which the base pass hook cannot reach.

### PSO Precaching

Graphics PSOs for the light and sky passes are precached at startup for the current configuration: the shadow quality of `r.ShadowQuality`. Other shadow qualities compile when first used.

## Shadow Tint

Where no light reaches, the sky pass shades the NPR shadow side with the shadow color (`NPR_ShadowColor`, the material's Subsurface Color) by the shadow tint (`NPR_ShadowTint`, stored as Opacity = 1 - ShadowTint):

```text
T      = ShadowTint
Shadow = lerp(DiffuseColor, ShadowColor, 1 - (1 - T)^2) * lerp(Sky, 1 / PreExposure, T^2) * AO
```

`0` is a plain shadow (the base color under the sky), `1` the shadow color as is on screen. Near `1` the shadow ignores the lighting, so in a dark scene it can be brighter than the lit side.

The engine fades the contact shadows of subsurface shading models by the Opacity, so a full tint has none.

`Lit` is how lit the pixel is: the directional light's toon band and shadow, or a local light's shadow. Each light pass writes `Lit` to `ShadowMask` (cleared to `0`, max-blended), so any light reaching a pixel takes it out of the tint; the sky pass reads it.

The shadow side has no specular and no reflection: the light's specular and the reflection environment (captures, sky, SSR) are scaled by `Lit`.

A surface with no light at all, sky included, is black. Keep a surface visible in darkness with the material's Emissive.

## Directional Shadows

CSM filtering follows the engine's deferred shadow projection: the same PCF kernel, transition scale and receiver bias (`r.Shadow.CSMReceiverBias`), and the same cascade fade regions (blend into the next cascade, fade out at the end of the last one). Cascade selection and the translated world → shadow matrices follow the engine's forward CSM.

### Normal Offset

CSM lookups are moved along the surface normal by the smallest distance that keeps the PCF kernel behind the receiver. This removes the per-facet self-shadow stripes that curved meshes get at grazing light angles, where the engine's slope bias is clamped (or, for Nanite casters, absent). `r.NPR.Shadow.NormalOffsetScale` controls it (`0` = engine behaviour, `1` = default). See [Docs/CSM_Normal_Offset.md](Docs/CSM_Normal_Offset.md).

## Sky Light

The NPR sky/reflection pass replaces the engine's sky lighting on opaque surfaces: the engine applies a movable sky light to them in its reflection pass, which does not run under NPR. The `SkyLighting` show flag stays on, so the real-time sky capture runs and translucency, height fog, local fog volumes and volumetric fog keep the engine's sky terms. A stationary sky light (with `r.SupportStationarySkylight`) is applied in the opaque base pass instead, whose shaders have the sky only when static lighting is allowed (`r.AllowStaticLighting`) or `r.SupportAllShaderPermutations` is on. There it would light the NPR shadow color as subsurface color, so the view's `SkylightScale` is set to black, which removes every engine sky term, those of translucency and fog included: in such projects use a movable sky light. The pass reads the sky light's cubemap and SH and tints them as the engine's `View.SkyLightColor`, including the real-time capture's pre-exposure.

NPR pixels get the sky SH as an ambient without a toon band, with the shadow tint where no light reached, scaled by the material's AO (see [Shadow Tint](#shadow-tint)); with static lighting allowed the GBuffer holds no AO, as for the engine's sky. `r.NPR.Sky.AmbientDirectionality` sets how much it depends on the normal: `0` (default) is the sky's mean irradiance for every normal, `1` the engine's per-normal sky diffuse. Other shading models get the engine's sky diffuse.

NPR surfaces take no baked lighting. The engine's base pass adds lightmap and volumetric lightmap lighting (static lights, a static sky light, indirect bounce) to the scene color times the diffuse color plus the subsurface color, which on NPR surfaces is the NPR shadow color. The engine drops it under Lumen GI, which NPR turns off, and a view extension cannot drop it alone: its scale is the post-process indirect lighting intensity, which also scales reflection captures (UE 5.8). In a project with static lighting allowed, light NPR surfaces with movable lights and leave the lighting unbuilt (World Settings > Force No Precomputed Lighting).

There is no screen-space ambient occlusion. The engine computes SSAO after the base pass, so it comes after the NPR passes, and only the engine's own lighting passes read it; the plugin turns it off (the view's AO intensity is set to 0). Sky diffuse and reflections on other shading models are occluded by the material's AO only.

## Reflections

The engine's reflection pass does not run while NPR is on (it shares the deferred lighting gate), so the NPR sky/reflection pass is the view's only reflection pass. Reflection captures and the Sky Light cubemap reflect on every lit pixel (on NPR pixels, only on their lit side), blurred by roughness and weighted by the environment BRDF, as in the engine's reflection environment; clear coat reflects in two layers.

Screen-space reflections are traced by the engine's SSR shader (`ScreenSpaceReflections` in `SSRTReflections.usf`) inside the sky pass and blended over the captures and sky as the engine blends them, with the engine's SSR settings:

- SSR runs only where the engine would trace it: the `ScreenSpaceReflections` show flag, a reflection method other than None (`r.ReflectionMethod`), `r.SSR.Quality` above 0, and a post-process SSR intensity of at least 1.
- Only surfaces smoother than the post-process **Max Roughness** reflect the scene: fully up to half of it, fading to nothing at it. Below SSR quality High (the lower of the post-process SSR quality and `r.SSR.Quality`) both points are halved. At the defaults (quality Medium, Max Roughness 0.6), roughness up to 0.15 reflects fully and 0.3 or more does not reflect the scene. Clear coat uses its top layer's roughness.
- The post-process **SSR Intensity** scales the reflection.
- The trace follows the SSR quality: Low and Medium trace one mirror ray, High and Epic several rays on the GGX lobe. Each quality is a permutation of the sky pass. Pipeline states are precached for no SSR and for the qualities `r.SSR.Quality` allows.

Hits read what the engine's SSR reads: the previous frame's SSR Input post-process output or its history (the TSR or TAA output, or the scene color with temporal anti-aliasing off), reprojected by velocity. Without one (the first frame after a camera cut or reset, or a view without post-processing) they read a copy of the current frame's lit scene color from before the sky pass. Unlike the engine, `r.SSR.HalfResSceneColor` is not followed (the full-resolution history is read), and there is no SSR temporal pass: with TSR or TAA the engine has none either, while with temporal anti-aliasing off the engine adds one and the plugin's SSR stays noisy.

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
| NPR shadow color | `GBufferD.rgb` (the material's Subsurface Color) |
| NPR shadow tint | `1 - GBufferD.a` (the material's Opacity) |
| Shadow mask | `ShadowMask`, accumulated with max blending across light passes |
| Reflection-capture culling grid | `ForwardLightStruct` in the sky/reflection pass |

## Requirements

Substrate must be off (Project Settings > Rendering, restart required). The engine converts Preintegrated Skin to a Substrate slab, which keeps no NPR data, so under Substrate the plugin stays off and says so at editor startup.

While NPR is on, the plugin overrides these itself; `r.NPR.Off` restores them:

- Off: deferred lighting, MegaLights, Subsurface Scattering (show flags); Lumen GI, SSAO (view post-process settings); Virtual Shadow Maps (`r.Shadow.Virtual.Enable=0`)
- On: `r.shadow.ShadowMapsRenderEarly=1`, `r.Visibility.LocalLightPrimitiveInteraction=1`

## Installation

1. Copy the `NPRRenderer` folder to the project's `Plugins` directory.
2. Generate project files.
3. Enable **NPR Renderer** in **Edit > Plugins** in the Editor.

## Usage

### Material Setup

NPR shading is opt-in per material: set the material's Shading Model to **Preintegrated Skin**. Other shading models are lit as the engine lights them. The material's **Subsurface Color** is the shadow color (see [Shadow Tint](#shadow-tint)).

The plugin generates the `MF_NPR_Encode` material function at `/Game/NPR/MaterialFunctions/MF_NPR_Encode` when the editor starts and the file is missing. It accepts the material's PBR values and NPR shadow controls, then provides encoded outputs for the material's standard inputs. Its inputs and outputs have fixed Ids, so materials keep their connections when it is generated again: delete it to get the plugin's version back.

In each material, add a **Material Function Call** to the function and connect its outputs to the corresponding material inputs:

| Material-function output | Material input |
| --- | --- |
| `Metallic` | `Metallic` |
| `Specular` | `Specular` |
| `Roughness` | `Roughness` |
| `Opacity` | `Opacity` |
| `Subsurface Color` | `Subsurface Color` |

Or select materials in the Content Browser and choose **NPR: Set Up Material** from the context menu. In each material it adds the function call, moves the nodes connected to the output node's `Metallic`, `Specular`, `Roughness` and `Subsurface Color` to the function inputs of the same name and `NPR_ShadowColor`, connects the function outputs to the output node as above, and sets the Shading Model to Preintegrated Skin. A node connected to `Opacity` is disconnected, as the Opacity holds the shadow tint. In a material that already uses the function, it updates that call the same way for the output node's pins not yet connected to it, such as outputs added to a regenerated function; a node on such a pin whose function input is already connected is disconnected. It skips translucent materials and keeps a shading model from a material expression. The changes can be undone and are not saved. A Material Editor open on the material is refreshed from it, which discards its edits not yet applied.

The function inputs are `Metallic`, `Specular`, `Roughness`, and the NPR shadow controls, 0 to 1 but the color:

| Input | Effect |
| --- | --- |
| `NPR_ShadowColor` | The shadow tint's color. Default black |
| `NPR_ShadowTint` | `0` a plain shadow, `1` the shadow color as is (see [Shadow Tint](#shadow-tint)). Default 0 |
| `NPR_ShadowThreshold` | Where the directional light's toon shadow begins on the half-Lambert term. `0` turns shadows off, shadow maps included |
| `NPR_ShadowSoftness` | Softness of the toon band edge and of the shadow edge |
| `NPR_Reserved` | Encoded with Specular, not read by the renderer |

Each GBuffer channel holds a PBR value and its NPR control at 16 levels each (`Shaders/Public/NPREncoding.ush`).

#### Material Attributes

For materials that use Material Attributes the plugin also generates `MF_NPR_EncodeAttributes` next to `MF_NPR_Encode`. It takes the attributes and the NPR inputs above but `NPR_Reserved`, encodes the attributes' Metallic, Specular and Roughness with `MF_NPR_Encode`, and returns the attributes with the five outputs above set. Place it right before the output node: blending encoded attributes (`BlendMaterialAttributes`, material layers) breaks them. **NPR: Set Up Material** inserts it there.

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
