// SPDX-License-Identifier: Apache-2.0
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <jni.h>
#include <cstdio>
#include <string>
namespace {
struct Session {
  EGLDisplay d = EGL_NO_DISPLAY;
  EGLSurface s = EGL_NO_SURFACE;
  EGLContext c = EGL_NO_CONTEXT;
  ~Session() {
    if (d == EGL_NO_DISPLAY) return;
    eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (c != EGL_NO_CONTEXT) eglDestroyContext(d, c);
    if (s != EGL_NO_SURFACE) eglDestroySurface(d, s);
    eglTerminate(d);
    eglReleaseThread();
  }
};
GLuint shader(GLenum type, const char* text) {
  GLuint id = glCreateShader(type);
  glShaderSource(id, 1, &text, nullptr); glCompileShader(id);
  GLint compiled = 0; glGetShaderiv(id, GL_COMPILE_STATUS, &compiled);
  return compiled ? id : 0;
}
std::string pixels(bool wrong) {
  Session a;
  a.d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (!eglInitialize(a.d, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API)) return "init";
  const EGLint wanted[]{EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,
    EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE};
  EGLConfig cfg; EGLint n=0;
  if (!eglChooseConfig(a.d,wanted,&cfg,1,&n) || n!=1) return "config";
  const EGLint size[]{EGL_WIDTH,32,EGL_HEIGHT,32,EGL_NONE};
  const EGLint vers[]{EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
  a.s=eglCreatePbufferSurface(a.d,cfg,size); a.c=eglCreateContext(a.d,cfg,EGL_NO_CONTEXT,vers);
  if (a.s==EGL_NO_SURFACE || a.c==EGL_NO_CONTEXT || !eglMakeCurrent(a.d,a.s,a.s,a.c)) return "context";
  glViewport(0,0,32,32); glDisable(GL_DITHER); glDisable(GL_BLEND);
  const auto vs=shader(GL_VERTEX_SHADER,"attribute vec2 p; varying vec2 uv; void main(){uv=(p+1.)*.5;gl_Position=vec4(p,0.,1.);}");
  const auto fs=shader(GL_FRAGMENT_SHADER,"precision mediump float; varying vec2 uv; uniform sampler2D t;uniform vec4 mask; void main(){gl_FragColor=texture2D(t,uv)*mask;}");
  if (!vs || !fs) return "shader";
  GLuint program=glCreateProgram(); glAttachShader(program,vs); glAttachShader(program,fs);
  glBindAttribLocation(program,0,"p"); glLinkProgram(program); GLint linked=0;
  glGetProgramiv(program,GL_LINK_STATUS,&linked); if (!linked) return "link";
  glUseProgram(program);
  const auto mask=glGetUniformLocation(program,"mask"), sampler=glGetUniformLocation(program,"t");
  if (mask<0 || sampler<0) return "uniform";
  // A diagonal divides the pbuffer: (6,6) and (22,4) are interior;
  // (25,25) is outside the triangle. No sample sits on an edge.
  const GLfloat verts[]{-1,-1, 1,-1, -1,1};
  glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,0,verts); glEnableVertexAttribArray(0);
  GLuint tex; glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
  const GLubyte data[]{255,0,0,255, static_cast<GLubyte>(wrong ? 0 : 255),255,0,255};
  glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,2,1,0,GL_RGBA,GL_UNSIGNED_BYTE,data);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
  glUniform1i(sampler,0); glClearColor(0,0,1,1); glClear(GL_COLOR_BUFFER_BIT);
  std::string out;
  auto sample=[&](int x,int y) {
    GLubyte p[4]{}; glReadPixels(x,y,1,1,GL_RGBA,GL_UNSIGNED_BYTE,p);
    char hex[9]; snprintf(hex,sizeof(hex),"%02x%02x%02x%02x",p[0],p[1],p[2],p[3]);
    if (!out.empty()) out += ','; out += hex;
  };
  glFinish(); sample(6,6);
  glUniform4f(mask,1,1,1,1); glDrawArrays(GL_TRIANGLES,0,3); glFinish();
  sample(6,6); sample(22,4); sample(25,25);
  glUniform4f(mask,0,1,1,1); glDrawArrays(GL_TRIANGLES,0,3); glFinish();
  sample(6,6); sample(22,4); sample(25,25);
  if (glGetError()!=GL_NO_ERROR) return "GL error";
  return out;
}
}  // namespace
extern "C" JNIEXPORT jstring JNICALL Java_org_modavd_digitalis_testapp_D12_pixels(
    JNIEnv* env,jclass,jboolean wrong) {return env->NewStringUTF(pixels(wrong).c_str());}
