/*
 * Geometry shaders on drivers that have none but do have tessellation (zink on MoltenVK: Metal has no
 * geometry stage). Bambu Scan's SceneRenderer.dll needs 15 geometry shaders; each is recognised by the
 * BLAKE3 of its source and linked as an equivalent replacement:
 *
 *  - most become a tessellation evaluation shader. At tessellation level 1 (the GL default, used by
 *    zink's generated pass-through control shader) the triangle domain yields exactly the input
 *    triangle and the quad domain the 4 corners of the quad the geometry shader emits, so each TES
 *    invocation computes what the geometry shader writes for that one emitted vertex. Draws of
 *    points / triangles with such a program become 1- / 3-vertex patches (st_draw.c,
 *    draw_validate.c).
 *  - pure point pass-throughs are dropped; the fragment shader inputs are renamed to the vertex
 *    shader outputs they copy.
 *  - the quad wireframe overlay has no tessellation equivalent (Metal has no isolines), so it is
 *    drawn as triangles in line polygon mode: same edges plus each quad's diagonal.
 *
 * Unknown geometry shaders fail to link with a log line naming their hash, instead of reaching a
 * driver that cannot run them. Part of the Bambu Scan macOS port (wine-dlls/mesa-zink).
 */

#include <stdlib.h>
#include <string.h>

#include "main/gs_emul.h"
#include "main/shaderapi.h"
#include "main/shaderobj.h"
#include "main/shader_types.h"
#include "main/mtypes.h"
#include "state_tracker/st_glsl_to_nir.h"
#include "util/log.h"
#include "util/mesa-blake3.h"
#include "util/ralloc.h"

enum gs_emul_kind { GS_EMUL_TES, GS_EMUL_RENAME };

struct gs_emul {
   const char *blake3;          /* of the geometry shader source, as glShaderSource received it */
   enum gs_emul_kind kind;
   uint8_t patch_vertices;      /* TES: 1 for point input, 3 for triangles */
   bool wire;                   /* TES: draw in line polygon mode */
   const char *source;          /* TES source, or "from to from to ..." fragment input renames */
};

#define TRI "layout(triangles, equal_spacing, ccw) in;\n" \
            "#define BS_CORNER (gl_TessCoord.x > 0.5 ? 0 : gl_TessCoord.y > 0.5 ? 1 : 2)\n"
#define QUAD "layout(quads, equal_spacing, ccw) in;\n" \
             "#define BS_QUAD (2.0 * gl_TessCoord.xy - 1.0)\n"
#define FACE_NORMAL(out) \
   out " = cross(vec3(gl_in[1].gl_Position - gl_in[0].gl_Position), vec3(gl_in[2].gl_Position - gl_in[1].gl_Position));\n" \
   out " = -normalize(vec3(ProjectMatrix*vec4(" out ",0.0)));\n"

static const struct gs_emul table[] = {
   /* flat face normal */
   { "f49bab49ea37d300350c5dfafa4e10b0d238f2a4f70b4721ccc76e3345a7d90e", GS_EMUL_TES, 3, false,
     "#version 460 core\n" TRI
     "uniform mat4 ProjectMatrix;\nout vec3 g_normal;\n"
     "void main() {\n" FACE_NORMAL("g_normal")
     "  gl_Position = gl_in[BS_CORNER].gl_Position;\n}\n" },
   /* flat face normal + uv (two copies differing in whitespace) */
   { "e8cfff3118f9a9427c48b7bedb4549493f50d6a3bd7412398587c01d5a8f4020", GS_EMUL_TES, 3, false,
     "#version 440 core\n" TRI
     "uniform mat4 ProjectMatrix;\nin vec2 uv[];\nout vec2 g_uv;\nout vec3 g_normal;\n"
     "void main() {\n" FACE_NORMAL("g_normal")
     "  g_uv = uv[BS_CORNER];\n  gl_Position = gl_in[BS_CORNER].gl_Position;\n}\n" },
   { "04a3a721beef7bfac910b4360c5a409101da9eb29677e55bae6a6e55d2016f4a", GS_EMUL_TES, 3, false,
     "#version 440 core\n" TRI
     "uniform mat4 ProjectMatrix;\nin vec2 uv[];\nout vec2 g_uv;\nout vec3 g_normal;\n"
     "void main() {\n" FACE_NORMAL("g_normal")
     "  g_uv = uv[BS_CORNER];\n  gl_Position = gl_in[BS_CORNER].gl_Position;\n}\n" },
   /* per-face lit mesh with front/back materials */
   { "89f9156ab238aebb3cae93089d9d1d25c49b5950b286ede96b237eb32a09b6ac", GS_EMUL_TES, 3, false,
     "#version 410\n" TRI
     "uniform mat3 NormalMatrix;\nuniform mat4 ProjectMatrix;\nuniform vec4 matarial_front;\n"
     "uniform vec4 matarial_back;\nuniform vec3 LightPoision;\nuniform float alpha;\nin vec4 vocolor[];\n"
     "uniform int use_front_matarial;\nuniform int use_back_matarial;\nuniform vec3 lightColor;\n"
     "uniform float ambientStrength;\nuniform float specularStrength;\nuniform float diffuseStrength;\n"
     "uniform vec3 lightDirection;\nout vec4 color;\n"
     "void main() {\n"
     "  vec3 normal;\n" FACE_NORMAL("normal")
     "  vec3 LightPoision3 = normalize(lightDirection);\n"
     "  vec3 ambient = ambientStrength * lightColor;\n"
     "  float diff = dot(normal, LightPoision3);\n"
     "  float cosN = dot(normal, vec3(0, 0, 1));\n"
     "  float cosl = abs(dot(LightPoision3, normal));\n"
     "  float spec = pow(max(cosl, 0.0), 32);\n"
     "  vec3 specular = specularStrength * spec * lightColor;\n"
     "  int i = BS_CORNER;\n"
     "  if (cosN < 0) color = use_back_matarial > 0 ? matarial_back : vocolor[i];\n"
     "  else color = use_front_matarial > 0 ? matarial_front : vocolor[i];\n"
     "  vec3 diffuse = abs(diff) * lightColor * diffuseStrength;\n"
     "  vec3 result = min((diffuse + specular + ambient) * color.xyz, vec3(1.0, 1.0, 1.0));\n"
     "  color = vec4(result, alpha);\n"
     "  gl_Position = gl_in[i].gl_Position;\n}\n" },
   /* flat face normal + packed per-vertex color */
   { "d0c50d4c34731ff433622c178fd3fa95d0fb1df44d9d92b6f82b9d8b2c618dc7", GS_EMUL_TES, 3, false,
     "#version 460 core\n" TRI
     "uniform mat3 NormalMatrix;\nuniform mat4 ProjectMatrix;\nuniform vec3 lowlevel_color;\n"
     "uniform vec3 highlevel_color;\nuniform vec3 protect_color;\nuniform vec4 finelevel_color[5];\n"
     "uniform int color_mode;\nin float color[];\nout vec3 g_color;\nout vec3 g_normal;\n"
     "void decode_color(uint color, out vec3 out_color) {\n"
     "  uint fine_level = color & 0xffff;\n  uint protect_flag = color >> 24;\n"
     "  uint color_level = (color >> 16) & 0xff;\n"
     "  if (protect_flag == 0) {\n"
     "    if (fine_level == 0)\n"
     "      out_color = highlevel_color * float(color_level) / 15.0 + lowlevel_color * (1 - float(color_level) / 15.0);\n"
     "    else\n      out_color = finelevel_color[fine_level - 1].rgb;\n"
     "  } else {\n    out_color = protect_color;\n  }\n}\n"
     "void decode_color2(uint color, out vec3 out_color) {\n"
     "  out_color.r = float(color & 0xff) / 255.0;\n  out_color.g = float((color & 0xffff) >> 8) / 255.0;\n"
     "  out_color.b = float((color & 0xffffff) >> 16) / 255.0;\n}\n"
     "void main() {\n" FACE_NORMAL("g_normal")
     "  uint ucolor = floatBitsToUint(color[BS_CORNER]);\n"
     "  if (color_mode == 0) decode_color(ucolor, g_color); else decode_color2(ucolor, g_color);\n"
     "  gl_Position = gl_in[BS_CORNER].gl_Position;\n}\n" },
   /* flat face normal + per-vertex color */
   { "a9ae2fb22d9dac6f5000dff1042b0a08c779fe19763add85d8e6b57721b53fcc", GS_EMUL_TES, 3, false,
     "#version 460 core\n" TRI
     "uniform mat3 NormalMatrix;\nuniform mat4 ProjectMatrix;\nin vec3 color[];\nout vec3 g_color;\nout vec3 g_normal;\n"
     "void main() {\n" FACE_NORMAL("g_normal")
     "  g_color = color[BS_CORNER];\n  gl_Position = gl_in[BS_CORNER].gl_Position;\n}\n" },
   /* point -> clip-space quad of half size offset */
   { "d75ae07329aa47c7f9d8faf47e83bea60d7c5edb416a707b5e0f517558b68e52", GS_EMUL_TES, 1, false,
     "#version 440 core\n" QUAD
     "uniform vec2 offset;\nin vec4 color[];\nout vec4 g_color;\n"
     "void main() {\n  g_color = color[0];\n"
     "  gl_Position = gl_in[0].gl_Position + vec4(BS_QUAD * offset, 0.0, 0.0);\n}\n" },
   { "9392efdfbbb274e560c1b42d0e101a0973afc4a9907b1e16fcbb83ce817a5d8f", GS_EMUL_TES, 1, false,
     "#version 460 core\n" QUAD
     "uniform vec2 offset[8];\nin int point_fine_level[];\nin vec4 normalcolor[];\nflat out vec4 g_normalcolor;\n"
     "void main() {\n  g_normalcolor = normalcolor[0];\n"
     "  gl_Position = gl_in[0].gl_Position + vec4(BS_QUAD * offset[point_fine_level[0]], 0.0, 0.0);\n}\n" },
   { "b7df82aef098cebff95b42e11d387eb37364f0d205d0e30df71c7421c7741d56", GS_EMUL_TES, 1, false,
     "#version 460 core\n" QUAD
     "uniform vec2 offset[8];\nin int point_fine_level[];\nin vec3 normal[];\nin vec3 color[];\n"
     "out vec3 g_normal;\nout vec3 g_color;\n"
     "void main() {\n  g_normal = normal[0];\n  g_color = color[0];\n"
     "  vec2 p = gl_in[0].gl_Position.xy + BS_QUAD * offset[point_fine_level[0]];\n"
     "  gl_Position = vec4(p, gl_in[0].gl_Position.z, 1.0);\n}\n" },
   { "8427d3be14e6090ddcce170b4184dd0b9d80594b310834575bfcae9608ac1a2b", GS_EMUL_TES, 1, false,
     "#version 460 core\n" QUAD
     "uniform vec2 offset[8];\nin vec4 normalcolor[];\nflat out vec4 g_normalcolor;\n"
     "void main() {\n  g_normalcolor = normalcolor[0];\n"
     "  gl_Position = gl_in[0].gl_Position + vec4(BS_QUAD * offset[0], 0.0, 0.0);\n}\n" },
   { "de52fd941cb49d7bf6c275b433901fc606e515c87534b7e481da3eccff61219d", GS_EMUL_TES, 1, false,
     "#version 460 core\n" QUAD
     "uniform vec2 offset[8];\nin float normalcode[];\nin int weight_value[];\n"
     "flat out float g_normalcode;\nflat out int weight_value_out;\n"
     "void main() {\n  g_normalcode = normalcode[0];\n  weight_value_out = weight_value[0];\n"
     "  gl_Position = gl_in[0].gl_Position + vec4(BS_QUAD * offset[0], 0.0, 0.0);\n}\n" },
   { "6d9a865bb3d35d7b16ce2c3467dedb47736a6693216c1837c4621da79cf0cf38", GS_EMUL_TES, 1, false,
     "#version 440 core\n" QUAD
     "uniform vec2 offset;\n"
     "void main() {\n  gl_Position = gl_in[0].gl_Position + vec4(BS_QUAD * offset, 0.0, 0.0);\n}\n" },
   /* point pass-throughs */
   { "ab775b5b4dc8acc62fe2fc0ecc9af919d00c61d83745dcbbff023aced8e0eb74", GS_EMUL_RENAME, 0, false,
     "g_normalcolor normalcolor" },
   { "7b11057e71d202dcdb0071592337396bed44b68d53127c597377ffd05ff5dcac", GS_EMUL_RENAME, 0, false,
     "g_normalcode normalcode weight_value_out weight_value" },
   /* quad wireframe with depth bias (geometry shader skips the diagonal) */
   { "cad494aa619bcf295a9767d4050891d761a5a4d453054b064aab9c67f7483025", GS_EMUL_TES, 3, true,
     "#version 440 core\n" TRI
     "uniform float depth_bias;\n"
     "void main() {\n  vec4 position = gl_in[BS_CORNER].gl_Position;\n"
     "  position.z -= position.w * depth_bias;\n  gl_Position = position;\n}\n" },
};

static const struct gs_emul *
find_emul(const struct gl_shader *gs)
{
   char hex[BLAKE3_HEX_LEN];

   _mesa_blake3_format(hex, gs->source_blake3);
   for (unsigned i = 0; i < ARRAY_SIZE(table); i++)
      if (!strcmp(hex, table[i].blake3))
         return &table[i];
   mesa_logw("gs_emul: no replacement for geometry shader %s; the program will not link", hex);
   if (getenv("MESA_GS_EMUL_DUMP"))
      mesa_logw("gs_emul: source of %s:\n%s\n--- end %s", hex, gs->Source, hex);
   return NULL;
}

static bool
is_ident(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* Whole-word replacement of every "from to" pair in renames; returns a malloc'd copy of src. */
static char *
rename_idents(const char *src, const char *renames)
{
   size_t cap = strlen(src) * 2 + 64, len = 0;
   char *out = malloc(cap);
   const char *p = src;

   if (!out)
      return NULL;
   while (*p) {
      bool replaced = false;
      if (is_ident(*p) && (p == src || !is_ident(p[-1]))) {
         size_t n = 0;
         while (is_ident(p[n]))
            n++;
         for (const char *r = renames; *r; ) {
            const char *from = r, *to = strchr(from, ' ') + 1, *next = strchr(to, ' ');
            size_t from_len = to - 1 - from, to_len = next ? (size_t)(next - to) : strlen(to);
            if (from_len == n && !strncmp(p, from, n)) {
               if (len + to_len + 1 > cap)
                  out = realloc(out, cap = (len + to_len) * 2 + 64);
               memcpy(out + len, to, to_len);
               len += to_len;
               p += n;
               replaced = true;
               break;
            }
            r = next ? next + 1 : to + to_len;
         }
         if (!replaced) {
            if (len + n + 1 > cap)
               out = realloc(out, cap = (len + n) * 2 + 64);
            memcpy(out + len, p, n);
            len += n;
            p += n;
         }
         continue;
      }
      if (len + 2 > cap)
         out = realloc(out, cap *= 2);
      out[len++] = *p++;
   }
   out[len] = '\0';
   return out;
}

static struct gl_shader *
compile(struct gl_context *ctx, mesa_shader_stage stage, char *source)
{
   struct gl_shader *sh = _mesa_new_shader(0, stage);

   if (!sh) {
      free(source);
      return NULL;
   }
   sh->Source = source;
   _mesa_blake3_compute(source, strlen(source), sh->source_blake3);
   _mesa_compile_shader(ctx, sh);
   if (!sh->CompileStatus) {
      mesa_loge("gs_emul: replacement %s shader failed to compile:\n%s",
                _mesa_shader_stage_to_string(stage), sh->InfoLog ? sh->InfoLog : "");
      _mesa_delete_shader(ctx, sh);
      return NULL;
   }
   return sh;
}

void
_mesa_gs_emul_link_shader(struct gl_context *ctx, struct gl_shader_program *shProg)
{
   struct gl_shader **saved = shProg->Shaders, **shaders;
   unsigned n = shProg->NumShaders, gs_idx = n, fs_idx = n;
   struct gl_shader *repl = NULL;
   const struct gs_emul *e;

   if (ctx->Const.GSEmulation)
      for (unsigned i = 0; i < n; i++) {
         if (saved[i]->Stage == MESA_SHADER_GEOMETRY)
            gs_idx = i;
         else if (saved[i]->Stage == MESA_SHADER_FRAGMENT)
            fs_idx = i;
      }
   if (gs_idx == n) {
      st_link_shader(ctx, shProg);
      return;
   }

   e = find_emul(saved[gs_idx]);
   if (e && e->kind == GS_EMUL_TES)
      repl = compile(ctx, MESA_SHADER_TESS_EVAL, strdup(e->source));
   else if (e && fs_idx < n)
      repl = compile(ctx, MESA_SHADER_FRAGMENT, rename_idents(saved[fs_idx]->Source, e->source));
   if (!repl || !(shaders = malloc(n * sizeof(*shaders)))) {
      /* link anyway so the program gets its normal status and info log, then fail it */
      st_link_shader(ctx, shProg);
      shProg->data->LinkStatus = LINKING_FAILURE;
      ralloc_strcat(&shProg->data->InfoLog, "error: geometry shaders are not supported by this driver\n");
      if (repl)
         _mesa_delete_shader(ctx, repl);
      return;
   }

   /* link against the replacement, then give the program its own shader list back */
   memcpy(shaders, saved, n * sizeof(*shaders));
   if (e->kind == GS_EMUL_TES) {
      shaders[gs_idx] = repl;
   } else {
      shaders[fs_idx] = repl;
      shaders[gs_idx] = shaders[n - 1];
      shProg->NumShaders = n - 1;
   }
   shProg->Shaders = shaders;
   st_link_shader(ctx, shProg);
   shProg->Shaders = saved;
   shProg->NumShaders = n;
   free(shaders);
   _mesa_delete_shader(ctx, repl);

   if (shProg->data->LinkStatus && e->kind == GS_EMUL_TES) {
      struct gl_program *tes = shProg->_LinkedShaders[MESA_SHADER_TESS_EVAL]->Program;
      tes->gs_emul_patch_vertices = e->patch_vertices;
      tes->gs_emul_wire = e->wire;
   }
}
