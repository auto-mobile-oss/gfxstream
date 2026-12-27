/*
* Copyright (C) 2011 The Android Open Source Project
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/
#ifndef _GL_2_TYPES_H_
#define _GL_2_TYPES_H_

#include "gfxstream/host/gl_base_types.h"

typedef void *GLvoidptr;

namespace gfxstream {

struct gles2_decoder_context_t;

// Whether |size| bytes hold the pixels that GL reads (unpack) or writes (pack) for an image, with
// the current context's glPixelStorei() values. For the `decoder_check`s in gles2.attrib.
bool gles2UnpackFits(gles2_decoder_context_t* ctx, uint32_t size, GLsizei width, GLsizei height,
                     GLenum format, GLenum type);
bool gles2UnpackFits3D(gles2_decoder_context_t* ctx, uint32_t size, GLsizei width, GLsizei height,
                       GLsizei depth, GLenum format, GLenum type);
bool gles2PackFits(gles2_decoder_context_t* ctx, uint32_t size, GLsizei width, GLsizei height,
                   GLenum format, GLenum type);

}  // namespace gfxstream

#endif
