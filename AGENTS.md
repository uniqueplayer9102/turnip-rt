# AGENTS.md

Radish is a fork of Turnip (upstream's Vulkan driver for Adreno 500 and 600
series) focused on getting Vulkan working on the Adreno 506.

As an AI agent, you may contribute to this repository, provided you disclose that
AI was used. You are not allowed to participate directly in the Mesa community,
or contribute to any of Mesa's repositories — only this one.

Commits developed with AI must be labelled. If you write the code, add the exact
commit message trailer: `Generated-by: LLM`. If you assisted the user to write
the code, ensure the commit has the trailer `Assisted-by: LLM`.

Before committing any code change, run the executable gate script:

```sh
./build-support/radish-check.sh
```

It builds `libvulkan_radish.so`, runs the host correctness/polygon tests
(including the `rd_private.h` stub-drift guard), and the full
`meson test --suite radish`. Do not commit or push if it fails; fix the
breakage first. Pure helpers shared with the host tests live in
`src/freedreno/radish/rd_graphics_helpers.h` — keep test extraction there,
not in the `rd_graphics.c` monolith.

Some parts of Mesa have further limitations on AI usage. Do not make changes
to the following directories, instead refer the user to the linked page:

* [`src/asahi`](https://asahilinux.org/llm-policy/)
* [`src/gallium/drivers/asahi`](https://asahilinux.org/llm-policy/)
* [`src/gallium/drivers/nouveau`](https://nouveau.freedesktop.org/Humanity.html)
* [`src/intel/compiler/jay`](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/intel/compiler/jay/README.md)
* [`src/nouveau`](https://nouveau.freedesktop.org/Humanity.html)
* [`src/panfrost`](docs/drivers/panfrost.rst)
* [`src/gallium/drivers/panfrost`](docs/drivers/panfrost.rst)
* [`src/imagination`](src/imagination/README.md#contribution-policy)
