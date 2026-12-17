# SPDX-License-Identifier: Apache-2.0
# Build: pip install -r docs/requirements.txt && sphinx-build -W docs build/docs
import pathlib
import re

project = "qnot"
author = "Giovanni Vergine"
copyright = "Giovanni Vergine. Apache-2.0"
cmake = pathlib.Path(__file__).parent.parent / "CMakeLists.txt"
release = version = re.search(r"project\(qnot VERSION (\S+)", cmake.read_text())[1]

extensions = ["myst_parser", "sphinxcontrib.mermaid", "sphinx_llms_txt"]
myst_enable_extensions = ["colon_fence", "deflist"]
myst_heading_anchors = 3
# Plain ```mermaid blocks, which GitHub draws, too.
myst_fence_as_directive = ["mermaid"]

mermaid_height = "auto"
mermaid_fullscreen = False

html_theme = "furo"
html_static_path = ["_static"]
html_css_files = ["manual.css"]
html_js_files = ["manual.js"]
html_title = f"qnot {release}"
html_baseurl = "https://gvergine.github.io/qnot/"
html_theme_options = {
    "source_repository": "https://github.com/gvergine/qnot/",
    "source_branch": "master",
    "source_directory": "docs/",
}

llms_txt_summary = (
    "qnot gives QNX 8 programs access to files and devices on other QNX 8 nodes "
    "through the path /net/<node>/. It covers a part of Qnet, which QNX 8 does "
    "not include, and runs in user space."
)
