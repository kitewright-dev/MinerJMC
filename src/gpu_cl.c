#include "gpu_cl.h"
#include "util.h"
#ifdef _WIN32
#  define CLAPI __stdcall
#else
#  define CLAPI
#  include <dlfcn.h>
#endif

typedef int32_t cl_int; typedef uint32_t cl_uint; typedef uint64_t cl_ulong; typedef cl_uint cl_bool;
typedef struct _p *cl_platform_id; typedef struct _d *cl_device_id; typedef struct _c *cl_context;
typedef struct _q *cl_command_queue; typedef struct _m *cl_mem; typedef struct _pr *cl_program;
typedef struct _k *cl_kernel; typedef struct _e *cl_event;
typedef cl_ulong cl_bitfield;
#define CL_SUCCESS 0
#define CL_DEVICE_TYPE_GPU (1u << 2)
#define CL_DEVICE_TYPE_ALL 0xFFFFFFFFu
#define CL_DEVICE_NAME 0x102B
#define CL_DEVICE_MAX_COMPUTE_UNITS 0x1002
#define CL_PLATFORM_NAME 0x0902
#define CL_MEM_READ_WRITE (1u << 0)
#define CL_TRUE 1
#define CL_PROGRAM_BUILD_LOG 0x1183

static struct {
    cl_int (CLAPI *GetPlatformIDs)(cl_uint, cl_platform_id *, cl_uint *);
    cl_int (CLAPI *GetPlatformInfo)(cl_platform_id, cl_uint, size_t, void *, size_t *);
    cl_int (CLAPI *GetDeviceIDs)(cl_platform_id, cl_bitfield, cl_uint, cl_device_id *, cl_uint *);
    cl_int (CLAPI *GetDeviceInfo)(cl_device_id, cl_uint, size_t, void *, size_t *);
    cl_context (CLAPI *CreateContext)(const intptr_t *, cl_uint, const cl_device_id *, void *, void *, cl_int *);
    cl_command_queue (CLAPI *CreateCommandQueue)(cl_context, cl_device_id, cl_bitfield, cl_int *);
    cl_program (CLAPI *CreateProgramWithSource)(cl_context, cl_uint, const char **, const size_t *, cl_int *);
    cl_int (CLAPI *BuildProgram)(cl_program, cl_uint, const cl_device_id *, const char *, void *, void *);
    cl_int (CLAPI *GetProgramBuildInfo)(cl_program, cl_device_id, cl_uint, size_t, void *, size_t *);
    cl_kernel (CLAPI *CreateKernel)(cl_program, const char *, cl_int *);
    cl_mem (CLAPI *CreateBuffer)(cl_context, cl_bitfield, size_t, void *, cl_int *);
    cl_int (CLAPI *SetKernelArg)(cl_kernel, cl_uint, size_t, const void *);
    cl_int (CLAPI *EnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *, const size_t *, cl_uint, const cl_event *, cl_event *);
    cl_int (CLAPI *EnqueueReadBuffer)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, void *, cl_uint, const cl_event *, cl_event *);
    cl_int (CLAPI *EnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, const void *, cl_uint, const cl_event *, cl_event *);
    cl_int (CLAPI *Finish)(cl_command_queue);
    cl_int (CLAPI *ReleaseMemObject)(cl_mem);
    cl_int (CLAPI *ReleaseKernel)(cl_kernel);
    cl_int (CLAPI *ReleaseProgram)(cl_program);
    cl_int (CLAPI *ReleaseCommandQueue)(cl_command_queue);
    cl_int (CLAPI *ReleaseContext)(cl_context);
} cl;

static bool g_cl_loaded = false, g_cl_tried = false;

static bool cl_load(void) {
    if (g_cl_tried) return g_cl_loaded;
    g_cl_tried = true;
#ifdef _WIN32
    HMODULE h = LoadLibraryA("OpenCL.dll");
#  define SYM(n) (void *)GetProcAddress(h, n)
#else
    static const char *libs[] = { "libOpenCL.so.1", "libOpenCL.so", "/system/vendor/lib64/libOpenCL.so",
                                  "/system/lib64/libOpenCL.so", "/vendor/lib64/libOpenCL.so",
                                  "/system/vendor/lib64/egl/libGLES_mali.so", NULL };
    void *h = NULL;
    for (int i = 0; libs[i] && !h; i++) h = dlopen(libs[i], RTLD_NOW);
#  define SYM(n) dlsym(h, n)
#endif
    if (!h) return false;
#define L(field, name) do { *(void **)&cl.field = SYM(name); if (!cl.field) return false; } while (0)
    L(GetPlatformIDs, "clGetPlatformIDs"); L(GetPlatformInfo, "clGetPlatformInfo");
    L(GetDeviceIDs, "clGetDeviceIDs"); L(GetDeviceInfo, "clGetDeviceInfo");
    L(CreateContext, "clCreateContext"); L(CreateCommandQueue, "clCreateCommandQueue");
    L(CreateProgramWithSource, "clCreateProgramWithSource"); L(BuildProgram, "clBuildProgram");
    L(GetProgramBuildInfo, "clGetProgramBuildInfo"); L(CreateKernel, "clCreateKernel");
    L(CreateBuffer, "clCreateBuffer"); L(SetKernelArg, "clSetKernelArg");
    L(EnqueueNDRangeKernel, "clEnqueueNDRangeKernel"); L(EnqueueReadBuffer, "clEnqueueReadBuffer");
    L(EnqueueWriteBuffer, "clEnqueueWriteBuffer"); L(Finish, "clFinish");
    L(ReleaseMemObject, "clReleaseMemObject"); L(ReleaseKernel, "clReleaseKernel");
    L(ReleaseProgram, "clReleaseProgram"); L(ReleaseCommandQueue, "clReleaseCommandQueue");
    L(ReleaseContext, "clReleaseContext");
    g_cl_loaded = true; return true;
}

/* in[0..7]=midstate, in[8..10]=tail words, in[11]=target top word, in[12]=base nonce,
 * in[16..23]=state after rounds 0..2 of the first hash (they do not depend on the nonce).
 * out[0]=candidate count, out[1..15]=nonces
 * The second hash stops after round 60: the only word tested (digest word 7) is final by then. */
static const char KERNEL_SRC[] =
"#define RR(x,n) rotate((uint)(x),(uint)(32-(n)))\n"
"#define BS(x) (as_uint(as_uchar4(x).wzyx))\n"
"#define R(a,b,c,d,e,f,g,h,k,w) { uint t=h+(RR(e,6)^RR(e,11)^RR(e,25))+bitselect(g,f,e)+k+(w); \\\n"
"  d+=t; h=t+(RR(a,2)^RR(a,13)^RR(a,22))+bitselect(a,b,a^c); }\n"
"#define X(x,y,z,u) (x+=(RR(y,7)^RR(y,18)^((y)>>3))+z+(RR(u,17)^RR(u,19)^((u)>>10)))\n"
"__kernel void sha256d_scan(__global const uint *in, __global uint *out){\n"
" uint nonce=in[12]+(uint)get_global_id(0);\n"
" uint w0=in[8],w1=in[9],w2=in[10],w3=BS(nonce),w4=0x80000000u,w5=0,w6=0,w7=0;\n"
" uint w8=0,w9=0,w10=0,w11=0,w12=0,w13=0,w14=0,w15=640;\n"
" uint v5=in[16],v6=in[17],v7=in[18],v0=in[19],v1=in[20],v2=in[21],v3=in[22],v4=in[23];\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0xe9b5dba5u,w3);\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x3956c25bu,w4);\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x59f111f1u,w5);\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x923f82a4u,w6);\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0xab1c5ed5u,w7);\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0xd807aa98u,w8);\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x12835b01u,w9);\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x243185beu,w10);\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x550c7dc3u,w11);\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x72be5d74u,w12);\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x80deb1feu,w13);\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x9bdc06a7u,w14);\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0xc19bf174u,w15);\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0xe49b69c1u,X(w0,w1,w9,w14));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0xefbe4786u,X(w1,w2,w10,w15));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x0fc19dc6u,X(w2,w3,w11,w0));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x240ca1ccu,X(w3,w4,w12,w1));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x2de92c6fu,X(w4,w5,w13,w2));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x4a7484aau,X(w5,w6,w14,w3));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x5cb0a9dcu,X(w6,w7,w15,w4));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x76f988dau,X(w7,w8,w0,w5));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x983e5152u,X(w8,w9,w1,w6));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0xa831c66du,X(w9,w10,w2,w7));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0xb00327c8u,X(w10,w11,w3,w8));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0xbf597fc7u,X(w11,w12,w4,w9));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0xc6e00bf3u,X(w12,w13,w5,w10));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0xd5a79147u,X(w13,w14,w6,w11));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x06ca6351u,X(w14,w15,w7,w12));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x14292967u,X(w15,w0,w8,w13));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x27b70a85u,X(w0,w1,w9,w14));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x2e1b2138u,X(w1,w2,w10,w15));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x4d2c6dfcu,X(w2,w3,w11,w0));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x53380d13u,X(w3,w4,w12,w1));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x650a7354u,X(w4,w5,w13,w2));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x766a0abbu,X(w5,w6,w14,w3));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x81c2c92eu,X(w6,w7,w15,w4));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x92722c85u,X(w7,w8,w0,w5));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0xa2bfe8a1u,X(w8,w9,w1,w6));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0xa81a664bu,X(w9,w10,w2,w7));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0xc24b8b70u,X(w10,w11,w3,w8));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0xc76c51a3u,X(w11,w12,w4,w9));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0xd192e819u,X(w12,w13,w5,w10));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0xd6990624u,X(w13,w14,w6,w11));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0xf40e3585u,X(w14,w15,w7,w12));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x106aa070u,X(w15,w0,w8,w13));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x19a4c116u,X(w0,w1,w9,w14));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x1e376c08u,X(w1,w2,w10,w15));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x2748774cu,X(w2,w3,w11,w0));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x34b0bcb5u,X(w3,w4,w12,w1));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x391c0cb3u,X(w4,w5,w13,w2));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x4ed8aa4au,X(w5,w6,w14,w3));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x5b9cca4fu,X(w6,w7,w15,w4));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x682e6ff3u,X(w7,w8,w0,w5));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x748f82eeu,X(w8,w9,w1,w6));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x78a5636fu,X(w9,w10,w2,w7));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x84c87814u,X(w10,w11,w3,w8));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x8cc70208u,X(w11,w12,w4,w9));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x90befffau,X(w12,w13,w5,w10));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0xa4506cebu,X(w13,w14,w6,w11));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0xbef9a3f7u,X(w14,w15,w7,w12));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0xc67178f2u,X(w15,w0,w8,w13));\n"
" w0=v0+in[0];w1=v1+in[1];w2=v2+in[2];w3=v3+in[3];w4=v4+in[4];w5=v5+in[5];w6=v6+in[6];w7=v7+in[7];\n"
" w8=0x80000000u;w9=0;w10=0;w11=0;w12=0;w13=0;w14=0;w15=256;\n"
" v0=0x6a09e667u;v1=0xbb67ae85u;v2=0x3c6ef372u;v3=0xa54ff53au;\n"
" v4=0x510e527fu;v5=0x9b05688cu;v6=0x1f83d9abu;v7=0x5be0cd19u;\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x428a2f98u,w0);\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x71374491u,w1);\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0xb5c0fbcfu,w2);\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0xe9b5dba5u,w3);\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x3956c25bu,w4);\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x59f111f1u,w5);\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x923f82a4u,w6);\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0xab1c5ed5u,w7);\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0xd807aa98u,w8);\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x12835b01u,w9);\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x243185beu,w10);\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x550c7dc3u,w11);\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x72be5d74u,w12);\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x80deb1feu,w13);\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x9bdc06a7u,w14);\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0xc19bf174u,w15);\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0xe49b69c1u,X(w0,w1,w9,w14));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0xefbe4786u,X(w1,w2,w10,w15));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x0fc19dc6u,X(w2,w3,w11,w0));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x240ca1ccu,X(w3,w4,w12,w1));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x2de92c6fu,X(w4,w5,w13,w2));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x4a7484aau,X(w5,w6,w14,w3));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x5cb0a9dcu,X(w6,w7,w15,w4));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x76f988dau,X(w7,w8,w0,w5));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x983e5152u,X(w8,w9,w1,w6));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0xa831c66du,X(w9,w10,w2,w7));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0xb00327c8u,X(w10,w11,w3,w8));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0xbf597fc7u,X(w11,w12,w4,w9));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0xc6e00bf3u,X(w12,w13,w5,w10));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0xd5a79147u,X(w13,w14,w6,w11));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x06ca6351u,X(w14,w15,w7,w12));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x14292967u,X(w15,w0,w8,w13));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x27b70a85u,X(w0,w1,w9,w14));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x2e1b2138u,X(w1,w2,w10,w15));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x4d2c6dfcu,X(w2,w3,w11,w0));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x53380d13u,X(w3,w4,w12,w1));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x650a7354u,X(w4,w5,w13,w2));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x766a0abbu,X(w5,w6,w14,w3));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x81c2c92eu,X(w6,w7,w15,w4));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x92722c85u,X(w7,w8,w0,w5));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0xa2bfe8a1u,X(w8,w9,w1,w6));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0xa81a664bu,X(w9,w10,w2,w7));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0xc24b8b70u,X(w10,w11,w3,w8));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0xc76c51a3u,X(w11,w12,w4,w9));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0xd192e819u,X(w12,w13,w5,w10));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0xd6990624u,X(w13,w14,w6,w11));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0xf40e3585u,X(w14,w15,w7,w12));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x106aa070u,X(w15,w0,w8,w13));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x19a4c116u,X(w0,w1,w9,w14));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x1e376c08u,X(w1,w2,w10,w15));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x2748774cu,X(w2,w3,w11,w0));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x34b0bcb5u,X(w3,w4,w12,w1));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x391c0cb3u,X(w4,w5,w13,w2));\n"
" R(v3,v4,v5,v6,v7,v0,v1,v2,0x4ed8aa4au,X(w5,w6,w14,w3));\n"
" R(v2,v3,v4,v5,v6,v7,v0,v1,0x5b9cca4fu,X(w6,w7,w15,w4));\n"
" R(v1,v2,v3,v4,v5,v6,v7,v0,0x682e6ff3u,X(w7,w8,w0,w5));\n"
" R(v0,v1,v2,v3,v4,v5,v6,v7,0x748f82eeu,X(w8,w9,w1,w6));\n"
" R(v7,v0,v1,v2,v3,v4,v5,v6,0x78a5636fu,X(w9,w10,w2,w7));\n"
" R(v6,v7,v0,v1,v2,v3,v4,v5,0x84c87814u,X(w10,w11,w3,w8));\n"
" R(v5,v6,v7,v0,v1,v2,v3,v4,0x8cc70208u,X(w11,w12,w4,w9));\n"
" R(v4,v5,v6,v7,v0,v1,v2,v3,0x90befffau,X(w12,w13,w5,w10));\n"
" if(BS(v7+0x5be0cd19u)<=in[11]){ uint idx=atomic_inc(&out[0]); if(idx<15) out[idx+1]=nonce; }\n"
"}\n";

/* rounds 0..2 of the first compression, done once per batch on the host */
static void pre_rounds(uint32_t s[8], const uint32_t w[3]) {
    static const uint32_t k[3] = { 0x428a2f98u, 0x71374491u, 0xb5c0fbcfu };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
    for (int i = 0; i < 3; i++) {
        uint32_t a = s[0], e = s[4];
        uint32_t t1 = s[7] + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & s[5]) ^ (~e & s[6])) + k[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & s[1]) ^ (a & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof *s);
        s[4] += t1; s[0] = t1 + t2;
    }
#undef ROR
}

struct gpu_dev {
    cl_device_id dev; cl_context ctx; cl_command_queue q; cl_program prog; cl_kernel k;
    cl_mem in, out; uint32_t batch; char name[128];
};

typedef struct { cl_platform_id p; cl_device_id d; } dref;

static int enumerate(dref *refs, gpu_info *info, int max, bool any_type) {
    cl_uint np = 0;
    if (cl.GetPlatformIDs(0, NULL, &np) != CL_SUCCESS || np == 0) return 0;
    cl_platform_id *ps = calloc(np, sizeof *ps); if (!ps) return 0;
    cl.GetPlatformIDs(np, ps, NULL);
    int n = 0;
    for (cl_uint i = 0; i < np; i++) {
        cl_uint nd = 0;
        if (cl.GetDeviceIDs(ps[i], any_type ? CL_DEVICE_TYPE_ALL : CL_DEVICE_TYPE_GPU, 0, NULL, &nd) != CL_SUCCESS || !nd) continue;
        cl_device_id *ds = calloc(nd, sizeof *ds); if (!ds) continue;
        cl.GetDeviceIDs(ps[i], any_type ? CL_DEVICE_TYPE_ALL : CL_DEVICE_TYPE_GPU, nd, ds, NULL);
        char pn[96] = ""; cl.GetPlatformInfo(ps[i], CL_PLATFORM_NAME, sizeof pn, pn, NULL);
        for (cl_uint j = 0; j < nd && n < max; j++, n++) {
            if (refs) { refs[n].p = ps[i]; refs[n].d = ds[j]; }
            if (info) {
                cl_uint cus = 0; memset(&info[n], 0, sizeof info[n]);
                snprintf(info[n].platform, sizeof info[n].platform, "%s", pn);
                cl.GetDeviceInfo(ds[j], CL_DEVICE_NAME, sizeof info[n].name, info[n].name, NULL);
                cl.GetDeviceInfo(ds[j], CL_DEVICE_MAX_COMPUTE_UNITS, sizeof cus, &cus, NULL);
                info[n].cus = cus;
            }
        }
        free(ds);
    }
    free(ps); return n;
}

int gpu_list(gpu_info *out, int max, bool any_type) {
    if (!cl_load()) return -1;
    return enumerate(NULL, out, max, any_type);
}

gpu_dev *gpu_open(int index, bool any_type, unsigned batch_log2, char *err, size_t errlen) {
    if (!cl_load()) { snprintf(err, errlen, "no OpenCL runtime found"); return NULL; }
    dref refs[32]; gpu_info info[32];
    int n = enumerate(refs, info, 32, any_type);
    if (index < 0 || index >= n) { snprintf(err, errlen, "GPU index %d out of range (%d found)", index, n); return NULL; }
    gpu_dev *g = calloc(1, sizeof *g); if (!g) return NULL;
    cl_int e;
    g->dev = refs[index].d;
    snprintf(g->name, sizeof g->name, "%s", info[index].name);
    g->batch = 1u << (batch_log2 > 30 ? 30 : batch_log2);
    g->ctx = cl.CreateContext(NULL, 1, &g->dev, NULL, NULL, &e);
    if (e != CL_SUCCESS) { snprintf(err, errlen, "clCreateContext failed (%d)", e); goto fail; }
    g->q = cl.CreateCommandQueue(g->ctx, g->dev, 0, &e);
    if (e != CL_SUCCESS) { snprintf(err, errlen, "clCreateCommandQueue failed (%d)", e); goto fail; }
    const char *src = KERNEL_SRC; size_t sl = sizeof KERNEL_SRC - 1;
    g->prog = cl.CreateProgramWithSource(g->ctx, 1, &src, &sl, &e);
    if (e != CL_SUCCESS) { snprintf(err, errlen, "clCreateProgramWithSource failed (%d)", e); goto fail; }
    if (cl.BuildProgram(g->prog, 1, &g->dev, "-cl-std=CL1.2 -cl-mad-enable", NULL, NULL) != CL_SUCCESS) {
        char log[1024] = ""; cl.GetProgramBuildInfo(g->prog, g->dev, CL_PROGRAM_BUILD_LOG, sizeof log - 1, log, NULL);
        snprintf(err, errlen, "kernel build failed: %.900s", log); goto fail;
    }
    g->k = cl.CreateKernel(g->prog, "sha256d_scan", &e);
    if (e != CL_SUCCESS) { snprintf(err, errlen, "clCreateKernel failed (%d)", e); goto fail; }
    g->in = cl.CreateBuffer(g->ctx, CL_MEM_READ_WRITE, 24 * sizeof(uint32_t), NULL, &e);
    if (e != CL_SUCCESS) goto bufail;
    g->out = cl.CreateBuffer(g->ctx, CL_MEM_READ_WRITE, 16 * sizeof(uint32_t), NULL, &e);
    if (e != CL_SUCCESS) goto bufail;
    cl.SetKernelArg(g->k, 0, sizeof(cl_mem), &g->in);
    cl.SetKernelArg(g->k, 1, sizeof(cl_mem), &g->out);
    return g;
bufail:
    snprintf(err, errlen, "clCreateBuffer failed (%d)", e);
fail:
    gpu_close(g); return NULL;
}

uint32_t gpu_batch(const gpu_dev *g) { return g->batch; }
const char *gpu_name(const gpu_dev *g) { return g->name; }

int gpu_scan(gpu_dev *g, const work_t *w, uint32_t start, uint32_t count, uint32_t *cands, int maxc) {
    uint32_t in[24] = { 0 }, out[16] = { 0 };
    memcpy(in, w->mid, 32); memcpy(in + 8, w->tail, 12);
    in[11] = w->target[7]; in[12] = start;
    memcpy(in + 16, w->mid, 32); pre_rounds(in + 16, w->tail);
    size_t gsz = count;
    if (cl.EnqueueWriteBuffer(g->q, g->in, CL_TRUE, 0, sizeof in, in, 0, NULL, NULL) != CL_SUCCESS) return -1;
    if (cl.EnqueueWriteBuffer(g->q, g->out, CL_TRUE, 0, sizeof out, out, 0, NULL, NULL) != CL_SUCCESS) return -1;
    if (cl.EnqueueNDRangeKernel(g->q, g->k, 1, NULL, &gsz, NULL, 0, NULL, NULL) != CL_SUCCESS) return -1;
    if (cl.EnqueueReadBuffer(g->q, g->out, CL_TRUE, 0, sizeof out, out, 0, NULL, NULL) != CL_SUCCESS) return -1;
    int n = (int)(out[0] > 15 ? 15 : out[0]);
    if (n > maxc) n = maxc;
    for (int i = 0; i < n; i++) cands[i] = out[1 + i];
    return n;
}

void gpu_close(gpu_dev *g) {
    if (!g) return;
    if (g->in) cl.ReleaseMemObject(g->in);
    if (g->out) cl.ReleaseMemObject(g->out);
    if (g->k) cl.ReleaseKernel(g->k);
    if (g->prog) cl.ReleaseProgram(g->prog);
    if (g->q) cl.ReleaseCommandQueue(g->q);
    if (g->ctx) cl.ReleaseContext(g->ctx);
    free(g);
}
