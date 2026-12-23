<p align="center" style="background-colour: #CCCCCC;">
  <a href="https://www.reactvision.xyz/">
    <img src="https://avatars.githubusercontent.com/u/74572641?s=200&v=4" alt="ReactVision logo" width="120px" height="120px">
  </a>
</p>

<p align="center">
  <a href="https://discord.gg/A6TaFNqwVc">
    <img src="https://img.shields.io/discord/774471080713781259?label=Discord" alt="Discord">
  </a>
</p>

# ViroCore, By ReactVision

ViroCore is the high-performance 3D rendering engine behind [ViroReact](https://github.com/ReactVision/viro) — one cross-platform C++ renderer, with a descriptive Java API, for building 3D, AR and VR experiences. It handles scene rendering, PBR lighting, animation, physics and AR integration so you can focus on the experience rather than low-level graphics.

| Platform | Graphics backend |
| --- | --- |
| Android | OpenGL ES |
| iOS | OpenGL ES |
| Apple visionOS | Metal, through a CompositorServices immersive space |
| Meta Horizon OS (Quest 2 / Pro / 3 / 3S; mixed reality on Quest 3 / 3S) | OpenGL ES through OpenXR |
| Web | WebGL2, compiled to WebAssembly and shipped as [`@reactvision/viro-web-renderer`](https://github.com/ReactVision/viro-web-renderer) |

ViroCore is MIT licensed and free forever.

> Most developers should build with **[`@reactvision/react-viro`](https://www.npmjs.com/package/@reactvision/react-viro)**, which wraps this engine behind a React Native API. This repository is the native renderer that ViroReact ships as a prebuilt library.

## Documentation

- ViroReact docs and guides: <https://viro-community.readme.io/docs/overview>
- Per-feature guides — VPS, co-location, visionOS, Quest, web, shaders, object detection: <https://viro-community.readme.io/docs/overview>
- Engine changes by release: [`CHANGELOG.md`](./CHANGELOG.md)

## Community

Discord is the best place to find the team and other developers building with ViroReact and ViroCore:

<a href="https://discord.gg/A6TaFNqwVc">
  <img src="https://discordapp.com/api/guilds/774471080713781259/widget.png?style=banner2" />
</a>

Found a bug? Please file it in this repository.

## Enterprise Support and Partners

For teams adopting XR at scale, the ReactVision team works directly with you on architecture, migrations from 8th Wall or Unity, performance audits, and shipping production experiences. <https://reactvision.xyz/contact>

For independent agencies and consultants vetted by the ReactVision team: <https://reactvision.xyz/partners>

## Powered by

[![JetBrains logo](https://resources.jetbrains.com/storage/products/company/brand/logos/jetbrains.svg)](https://jb.gg/OpenSource)

JetBrains supports ViroReact and ViroCore development through their [Open Source program](https://jb.gg/OpenSource).

## Supporters

A huge thank you to everyone who supports ongoing development by sponsoring us on GitHub: <https://github.com/sponsors/ReactVision>

## Find Out More

- Website: <https://reactvision.xyz>
- ViroReact: <https://reactvision.xyz/viro-react>
- ReactVision Studio: <https://studio.reactvision.xyz>
- Blog: <https://updates.reactvision.xyz>

## A little history…

ViroCore was originally developed by Viro Media and open-sourced in 2019. In late 2020 the Viro Community formed to maintain and modernise the project. In January 2025 Morrow Digital acquired it, and in late 2025 ReactVision was spun out as an independent company with a full-time team building the next generation of XR tooling — with ViroCore as the rendering engine at its core.

---

MIT licensed. © ReactVision, Inc.
