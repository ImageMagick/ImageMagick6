/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%    DDDD    IIIII   SSSSS  TTTTT  RRRR   IIIII  BBBB   U   U  TTTTT  EEEEE   %
%    D   D     I     SS       T    R   R    I    B   B  U   U    T    E       %
%    D   D     I      SSS     T    RRRR     I    BBBB   U   U    T    EEE     %
%    D   D     I        SS    T    R R      I    B   B  U   U    T    E       %
%    DDDDA   IIIII   SSSSS    T    R  R   IIIII  BBBB    UUU     T    EEEEE   %
%                                                                             %
%                      CCCC   AAA    CCCC  H   H  EEEEE                       %
%                     C      A   A  C      H   H  E                           %
%                     C      AAAAA  C      HHHHH  EEE                         %
%                     C      A   A  C      H   H  E                           %
%                      CCCC  A   A   CCCC  H   H  EEEEE                       %
%                                                                             %
%                                                                             %
%                 MagickCore Distributed Pixel Cache Methods                  %
%                                                                             %
%                              Software Design                                %
%                                   Cristy                                    %
%                                January 2013                                 %
%                                                                             %
%                                                                             %
%  Copyright @ 1999 ImageMagick Studio LLC, a non-profit organization         %
%  dedicated to making software imaging solutions freely available.           %
%                                                                             %
%  You may not use this file except in compliance with the License.  You may  %
%  obtain a copy of the License at                                            %
%                                                                             %
%    https://imagemagick.org/license/                                         %
%                                                                             %
%  Unless required by applicable law or agreed to in writing, software        %
%  distributed under the License is distributed on an "AS IS" BASIS,          %
%  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   %
%  See the License for the specific language governing permissions and        %
%  limitations under the License.                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
% A distributed pixel cache is an extension of the traditional pixel cache
% available on a single host.  The distributed pixel cache may span multiple
% servers so that it can grow in size and transactional capacity to support
% very large images.  Start up the pixel cache server on one or more machines.
% When you read or operate on an image and the local pixel cache resources are
% exhausted, ImageMagick contacts one or more of these remote pixel servers to
% store or retrieve pixels.
%
*/

/*
  Include declarations.
*/
#include "magick/studio.h"
#include "magick/cache.h"
#include "magick/cache-private.h"
#include "magick/distribute-cache.h"
#include "magick/distribute-cache-private.h"
#include "magick/exception.h"
#include "magick/exception-private.h"
#include "magick/geometry.h"
#include "magick/image.h"
#include "magick/image-private.h"
#include "magick/list.h"
#include "magick/locale_.h"
#include "magick/memory_.h"
#include "magick/nt-base-private.h"
#include "magick/policy.h"
#include "magick/random_.h"
#include "magick/registry.h"
#include "magick/semaphore.h"
#include "magick/splay-tree.h"
#include "magick/string_.h"
#include "magick/string-private.h"
#include "magick/version.h"
#include "magick/version-private.h"
#undef MAGICKCORE_HAVE_DISTRIBUTE_CACHE
#if defined(MAGICKCORE_HAVE_SOCKET) && defined(MAGICKCORE_THREAD_SUPPORT)
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#define CLOSE_SOCKET(socket) (void) close(socket)
#define HANDLER_RETURN_TYPE void *
#define HANDLER_RETURN_VALUE (void *) NULL
#define SOCKET_TYPE int
#define LENGTH_TYPE size_t
#define MAGICKCORE_HAVE_DISTRIBUTE_CACHE
#elif defined(MAGICKCORE_WINDOWS_SUPPORT) && !defined(__MINGW32__) && !defined(__MINGW64__)
#define CLOSE_SOCKET(socket) (void) closesocket(socket)
#define HANDLER_RETURN_TYPE DWORD WINAPI
#define HANDLER_RETURN_VALUE 0
#define SOCKET_TYPE SOCKET
#define LENGTH_TYPE int
#define MAGICKCORE_HAVE_DISTRIBUTE_CACHE
#define MAGICKCORE_HAVE_WINSOCK2 1
#else
#ifdef __VMS
#define CLOSE_SOCKET(socket) (void) close(socket)
#else
#define CLOSE_SOCKET(socket) 
#endif
#define HANDLER_RETURN_TYPE  void *
#define HANDLER_RETURN_VALUE  (void *) NULL
#define SOCKET_TYPE  int
#define LENGTH_TYPE size_t
#undef send
#undef recv
#define send(file,buffer,length,flags)  0
#define recv(file,buffer,length,flags)  0
#endif
#if defined(MAGICKCORE_HAVE_WINSOCK2)
#define DPC_INVALID_SOCKET  INVALID_SOCKET
#else
#define DPC_INVALID_SOCKET  (-1)
#endif

/*
  Define declarations.
*/
#define DPCAADExtent  64  /* bytes; authenticated request header */
#define DPCAuthTimeout  5.0  /* seconds; handshake deadline */
#define DPCCommandTimeout  5.0  /* seconds; deadline to receive a command */
#define DPCHostname  "127.0.0.1"
#define DPCIOTimeout  5.0  /* seconds; idle receive timeout, server sockets */
#define DPCKeyLength  8  /* bytes; session key on the wire (little-endian) */
#define DPCMacLength  32
#define DPCPendingConnections  10
#define DPCPort  6668
#define DPCScratchExtent  16384  /* bytes; send-side encryption buffer */
#define DPCSessionKeyLength  16  /* bytes; server nonce */
#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0
#endif
#if defined(MAGICKCORE_HAVE_WINSOCK2)
#  define DPC_EINTR  WSAEINTR
#  define DPC_ECONNRESET  WSAECONNRESET
#else
#  define DPC_EINTR  EINTR
#  define DPC_ECONNRESET  ECONNRESET
#endif

/*
  Typedef declarations.
*/
typedef struct
{
  uint32_t
    state[8];

  uint64_t
    count;

  unsigned char
    buffer[64];
} SHA256Hash;

static int
  ComputeHMACSHA256Mac(const void *,size_t,const void *,size_t,const void *,
    size_t,unsigned char *,size_t);

static void
  ComputeSHA256Hash(const unsigned char *,size_t,unsigned char [32]);

static inline MagickOffsetType
  dpc_send(SOCKET_TYPE,const MagickSizeType,const void *magick_restrict);

static SemaphoreInfo
  *dpc_semaphore = (SemaphoreInfo *) NULL;

#ifdef MAGICKCORE_HAVE_WINSOCK2
static SemaphoreInfo
  *winsock2_semaphore = (SemaphoreInfo *) NULL;

static WSADATA
  *wsaData = (WSADATA*) NULL;
#endif

static inline void WipeDPCKey(unsigned char *key,const size_t length)
{
  volatile unsigned char
    *p = key;

  size_t
    i;

  /*
    Clear key material; volatile keeps the stores from being optimized away.
  */
  for (i=0; i < length; i++)
    p[i]=0;
}

static inline char *DestroyDPCSecret(char *shared_secret)
{
  if (shared_secret != (char *) NULL)
    {
      WipeDPCKey((unsigned char *) shared_secret,strlen(shared_secret));
      shared_secret=DestroyString(shared_secret);
    }
  return((char *) NULL);
}

static inline char *GetDPCSharedSecret(void)
{
  char
    *shared_secret;

  /*
    An absent or empty shared secret is never acceptable.
  */
  shared_secret=GetPolicyValue("cache:shared-secret");
  if ((shared_secret != (char *) NULL) && (*shared_secret == '\0'))
    shared_secret=DestroyDPCSecret(shared_secret);
  return(shared_secret);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   A c q u i r e D i s t r i b u t e C a c h e I n f o                       %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  AcquireDistributeCacheInfo() allocates the DistributeCacheInfo structure.
%
%  The format of the AcquireDistributeCacheInfo method is:
%
%      DistributeCacheInfo *AcquireDistributeCacheInfo(ExceptionInfo *exception)
%
%  A description of each parameter follows:
%
%    o exception: return any errors or warnings in this structure.
%
*/

#if !defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static inline MagickOffsetType dpc_receive(SOCKET_TYPE magick_unused(file),
  const MagickSizeType magick_unused(length),
  unsigned char *magick_restrict magick_unused(message))
{
  magick_unreferenced(file);
  magick_unreferenced(length);
  magick_unreferenced(message);
  return(-1);
}

static inline MagickOffsetType dpc_receive_deadline(SOCKET_TYPE
  magick_unused(file),const MagickSizeType magick_unused(length),
  unsigned char *magick_restrict magick_unused(message),
  double magick_unused(deadline))
{
  magick_unreferenced(file);
  magick_unreferenced(length);
  magick_unreferenced(message);
  magick_unreferenced(deadline);
  return(-1);
}
#else
static inline int GetSocketError(void)
{
#if defined(MAGICKCORE_HAVE_WINSOCK2)
  return(WSAGetLastError());
#else
  return(errno);
#endif
}

static void ConfigureDPCSocket(SOCKET_TYPE file)
{
  int
    one = 1;

  /*
    Disable Nagle.
  */
  (void) setsockopt(file,IPPROTO_TCP,TCP_NODELAY,(const char *) &one,
    (socklen_t) sizeof(one));
#if defined(SO_NOSIGPIPE)
  /*
    macOS and the BSDs lack MSG_NOSIGNAL: suppress SIGPIPE on the socket so a
    peer that disconnects cannot terminate the process.
  */
  (void) setsockopt(file,SOL_SOCKET,SO_NOSIGPIPE,(const char *) &one,
    (socklen_t) sizeof(one));
#endif
}

static int SetSocketReceiveTimeout(SOCKET_TYPE file,double seconds)
{
  /*
    Set a receive timeout; zero (or less) means block indefinitely.
  */
  if (seconds < 0.0)
    seconds=0.0;
#if defined(MAGICKCORE_HAVE_WINSOCK2)
  {
    DWORD
      timeout = (DWORD) (seconds*1000.0);

    if ((seconds > 0.0) && (timeout == 0))
      timeout=1;  /* zero would mean "no timeout" */
    return(setsockopt(file,SOL_SOCKET,SO_RCVTIMEO,(const char *) &timeout,
      (int) sizeof(timeout)));
  }
#else
  {
    struct timeval
      tv;

    tv.tv_sec=(time_t) seconds;
    tv.tv_usec=(long) ((seconds-(double) tv.tv_sec)*1000000.0);
    if ((seconds > 0.0) && (tv.tv_sec == 0) && (tv.tv_usec == 0))
      tv.tv_usec=1000;  /* zero would mean "no timeout" */
    return(setsockopt(file,SOL_SOCKET,SO_RCVTIMEO,(const char *) &tv,
      (socklen_t) sizeof(tv)));
  }
#endif
}

static inline MagickOffsetType dpc_receive(SOCKET_TYPE file,
  const MagickSizeType length,unsigned char *magick_restrict message)
{
  int
    error;

  MagickOffsetType
    offset = 0;

  size_t
    chunk;

  ssize_t
    count;

  /*
    Receive exactly length bytes.  An expired SO_RCVTIMEO (EAGAIN,
    EWOULDBLOCK, WSAETIMEDOUT) is a failure: retrying it would let an idle
    peer pin a server thread forever.
  */
  while (offset < (MagickOffsetType) length)
  {
    chunk=(size_t) MagickMin(length-(MagickSizeType) offset,(MagickSizeType)
      MagickMaxBufferExtent);
    count=(ssize_t) recv(file,(char *) message+offset,(LENGTH_TYPE) chunk,0);
    if (count > 0)
      {
        offset+=(MagickOffsetType) count;
        continue;
      }
    if (count == 0)
      return(0);  /* orderly shutdown */
    error=GetSocketError();
    if (error == DPC_EINTR)
      continue;
    if (error == DPC_ECONNRESET)
      return(-2);
    return(-1);
  }
  return(offset);
}

static inline MagickOffsetType dpc_receive_deadline(SOCKET_TYPE file,
  const MagickSizeType length,unsigned char *magick_restrict message,
  const double deadline)
{
  int
    error;

  MagickOffsetType
    offset = 0,
    status = (-1);

  size_t
    chunk;

  ssize_t
    count;

  /*
    Enforce an absolute deadline for authentication and command reads, then
    restore the default idle timeout so later bulk reads are not left with a
    near-zero timeout.
  */
  while (offset < (MagickOffsetType) length)
  {
    double
      remaining = deadline-(double) time((time_t *) NULL);

    if (remaining <= 0.0)
      break;
    (void) SetSocketReceiveTimeout(file,remaining);
    chunk=(size_t) MagickMin(length-(MagickSizeType) offset,(MagickSizeType)
      MagickMaxBufferExtent);
    count=(ssize_t) recv(file,(char *) message+offset,(LENGTH_TYPE) chunk,0);
    if (count > 0)
      {
        offset+=(MagickOffsetType) count;
        continue;
      }
    if (count == 0)
      {
        status=0;
        break;
      }
    error=GetSocketError();
    if (error == DPC_EINTR)
      continue;
    if (error == DPC_ECONNRESET)
      status=(-2);
    break;  /* timeout expired == deadline reached */
  }
  if (offset >= (MagickOffsetType) length)
    status=offset;
  (void) SetSocketReceiveTimeout(file,DPCIOTimeout);
  return(status);
}
#endif

#if defined(MAGICKCORE_HAVE_WINSOCK2)
static void InitializeWinsock2(MagickBooleanType use_lock)
{
  if (use_lock != MagickFalse)
    {
      if (winsock2_semaphore == (SemaphoreInfo *) NULL)
        ActivateSemaphoreInfo(&winsock2_semaphore);
      LockSemaphoreInfo(winsock2_semaphore);
    }
  if (wsaData == (WSADATA *) NULL)
    {
      wsaData=(WSADATA *) AcquireMagickMemory(sizeof(WSADATA));
      if (WSAStartup(MAKEWORD(2,2),wsaData) != 0)
        ThrowFatalException(CacheFatalError,"WSAStartup failed");
    }
  if (use_lock != MagickFalse)
    UnlockSemaphoreInfo(winsock2_semaphore);
}
#endif

static inline uint64_t ROTL(uint64_t x,int b)
{
  return((x << b) | (x >> (64-b)));
}

static inline uint64_t U8TO64_LE(const uint8_t *p)
{
  return(((uint64_t) p[0] << 0)  | ((uint64_t) p[1] << 8)  |
         ((uint64_t) p[2] << 16) | ((uint64_t) p[3] << 24) |
         ((uint64_t) p[4] << 32) | ((uint64_t) p[5] << 40) |
         ((uint64_t) p[6] << 48) | ((uint64_t) p[7] << 56));
}

static inline void EncodeDPCSessionKey(const uint64_t session_key,
  unsigned char *p)
{
  size_t
    i;

  /*
    Serialize little-endian so mixed-endian hosts agree on the wire format.
  */
  for (i=0; i < DPCKeyLength; i++)
    p[i]=(unsigned char) (session_key >> (8*i));
}

static inline uint64_t DecodeDPCSessionKey(const unsigned char *p)
{
  return(U8TO64_LE(p));
}

static inline MagickBooleanType IsDPCSessionKeyEqual(const uint64_t a,
  const uint64_t b)
{
  volatile uint64_t
    difference = a ^ b;

  return(difference == 0 ? MagickTrue : MagickFalse);
}

static inline uint64_t SIPHash24(const uint8_t key[16],const uint8_t *message,
  const size_t length)
{
  const uint8_t
    *end = message+length-(length % 8);

  size_t
    i;

  uint64_t
    b = ((uint64_t) length) << 56,
    k0 = U8TO64_LE(key),
    k1 = U8TO64_LE(key+8),
    m,
    v0 = 0x736f6d6570736575ULL^k0,
    v1 = 0x646f72616e646f6dULL^k1,
    v2 = 0x6c7967656e657261ULL^k0,
    v3 = 0x7465646279746573ULL^k1;

  for ( ; message != end; message+=8)
  {
    m=U8TO64_LE(message);
    v3^=m;
    for (i=0; i < 2; i++)
    {
      v0+=v1; v1=ROTL(v1,13); v1^=v0; v0=ROTL(v0,32);
      v2+=v3; v3=ROTL(v3,16); v3^=v2;
      v0+=v3; v3=ROTL(v3,21); v3^=v0;
      v2+=v1; v1=ROTL(v1,17); v1^=v2; v2=ROTL(v2,32);
    }
    v0^=m;
  }
  switch (length & 0x07)
  {
    case 7: b|=((uint64_t) message[6]) << 48; magick_fallthrough;
    case 6: b|=((uint64_t) message[5]) << 40; magick_fallthrough;
    case 5: b|=((uint64_t) message[4]) << 32; magick_fallthrough;
    case 4: b|=((uint64_t) message[3]) << 24; magick_fallthrough;
    case 3: b|=((uint64_t) message[2]) << 16; magick_fallthrough;
    case 2: b|=((uint64_t) message[1]) << 8; magick_fallthrough;
    case 1: b|=((uint64_t) message[0]); magick_fallthrough;
    default: break;
  }
  v3^=b;
  for (i=0; i < 2; i++)
  {
    v0+=v1; v1=ROTL(v1,13); v1^=v0; v0=ROTL(v0,32);
    v2+=v3; v3=ROTL(v3,16); v3^=v2;
    v0+=v3; v3=ROTL(v3,21); v3^=v0;
    v2+=v1; v1=ROTL(v1,17); v1^=v2; v2=ROTL(v2,32);
  }
  v0^=b;
  v2^=0xff;
  for (i=0; i < 4; i++)
  {
    v0+=v1; v1=ROTL(v1,13); v1^=v0; v0=ROTL(v0,32);
    v2+=v3; v3=ROTL(v3,16); v3^=v2;
    v0+=v3; v3=ROTL(v3,21); v3^=v0;
    v2+=v1; v1=ROTL(v1,17); v1^=v2; v2=ROTL(v2,32);
  }
  return(v0^v1^v2^v3);
}

static inline void DeriveSipKeyFromSecret(const char *shared_secret,
  uint8_t key[16])
{
  unsigned char
    digest[32];

  /*
    Derive the SipHash key with SHA-256: every bit of the secret contributes
    (the former FNV/rotate mix was partly linear) and the result no longer
    depends on host byte order.
  */
  ComputeSHA256Hash((const unsigned char *) shared_secret,
    strlen(shared_secret),digest);
  (void) memcpy(key,digest,16);
  WipeDPCKey(digest,sizeof(digest));
}

static inline uint64_t GenerateSessionKey(const char *shared_secret,
  const unsigned char *nonce,size_t length)
{
  uint8_t
    key[16];

  uint64_t
    session_key;

  DeriveSipKeyFromSecret(shared_secret,key);
  session_key=SIPHash24(key,nonce,length);
  WipeDPCKey(key,sizeof(key));
  return(session_key);
}

static void InitializeSHA256Hash(SHA256Hash *sha256_hash)
{
  sha256_hash->count=0;
  sha256_hash->state[0]=0x6a09e667;
  sha256_hash->state[1]=0xbb67ae85;
  sha256_hash->state[2]=0x3c6ef372;
  sha256_hash->state[3]=0xa54ff53a;
  sha256_hash->state[4]=0x510e527f;
  sha256_hash->state[5]=0x9b05688c;
  sha256_hash->state[6]=0x1f83d9ab;
  sha256_hash->state[7]=0x5be0cd19;
}

static void TransformSHA256Hash(SHA256Hash *sha256_hash,
  const unsigned char data[])
{
#define EP0(x)  (ROTRIGHT(x,2) ^ ROTRIGHT(x,13) ^ ROTRIGHT(x,22))
#define EP1(x)  (ROTRIGHT(x,6) ^ ROTRIGHT(x,11) ^ ROTRIGHT(x,25))
#define CH(x,y,z)  (((x) & (y)) ^ (~(x) & (z)))
#define MAJ(x,y,z)  (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define ROTRIGHT(a,b)  (((a) >> (b)) | ((a) << (32-(b))))
#define SIG0(x)  (ROTRIGHT(x,7) ^ ROTRIGHT(x,18) ^ ((x) >> 3))
#define SIG1(x)  (ROTRIGHT(x,17) ^ ROTRIGHT(x,19) ^ ((x) >> 10))

  static const uint32_t K[64] =
  {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
  };

  uint32_t
    a,
    b,
    c,
    d,
    e,
    f,
    g,
    h,
    i,
    j,
    m[64];

  j=0;
  for (i=0; i < 16; i++, j+=4)
    m[i]=((uint32_t) data[j] << 24) | ((uint32_t) data[j+1] << 16) |
      ((uint32_t) data[j+2] << 8) | ((uint32_t) data[j+3]);
  for ( ; i < 64; i++)
    m[i]=SIG1(m[i-2])+m[i-7]+SIG0(m[i-15])+m[i-16];
  a=sha256_hash->state[0];
  b=sha256_hash->state[1];
  c=sha256_hash->state[2];
  d=sha256_hash->state[3];
  e=sha256_hash->state[4];
  f=sha256_hash->state[5];
  g=sha256_hash->state[6];
  h=sha256_hash->state[7];
  for (i=0; i < 64; i++)
  {
    uint32_t
      alpha = h+EP1(e)+CH(e,f,g)+K[i]+m[i],
      beta = EP0(a)+MAJ(a,b,c);

    h=g;
    g=f;
    f=e;
    e=d+alpha;
    d=c;
    c=b;
    b=a;
    a=alpha+beta;
  }
  sha256_hash->state[0]+=a;
  sha256_hash->state[1]+=b;
  sha256_hash->state[2]+=c;
  sha256_hash->state[3]+=d;
  sha256_hash->state[4]+=e;
  sha256_hash->state[5]+=f;
  sha256_hash->state[6]+=g;
  sha256_hash->state[7]+=h;
}

static void UpdateSHA256Hash(SHA256Hash *sha256_hash,const unsigned char *data,
  const size_t data_length)
{
  size_t
    i,
    index = (size_t) ((sha256_hash->count/8) % 64);

  sha256_hash->count+=(uint64_t) data_length*8;
  for (i=0; i < data_length; i++)
  {
    sha256_hash->buffer[index++]=data[i];
    if (index == 64)
      {
        TransformSHA256Hash(sha256_hash,sha256_hash->buffer);
        index=0;
      }
  }
}

static void FinalizeSHA256Hash(SHA256Hash *sha256_hash,unsigned char hash[32])
{
  size_t
     i,
     index = (size_t) ((sha256_hash->count/8) % 64),
     pad_length = (index < 56) ? (56-index) : (120-index);

  uint64_t
    bit_count = sha256_hash->count;

  unsigned char
    pad[64];

  pad[0]=0x80;
  (void) memset(pad+1,0,pad_length-1);
  UpdateSHA256Hash(sha256_hash,pad,pad_length);
  for (i=0; i < 8; i++)
    pad[i]=(unsigned char) (bit_count >> ((7-i)*8));
  UpdateSHA256Hash(sha256_hash,pad,8);
  for (i=0; i < 32; i++)
    hash[i]=(unsigned char) (sha256_hash->state[i/4] >> ((3-(i % 4))*8));
}

static void ComputeSHA256Hash(const unsigned char *data,size_t length,
  unsigned char hash[32])
{
  SHA256Hash
    sha256_hash;

  InitializeSHA256Hash(&sha256_hash);
  UpdateSHA256Hash(&sha256_hash,data,length);
  FinalizeSHA256Hash(&sha256_hash,hash);
}

static int ComputeHMACSHA256Mac(const void *key,size_t key_length,
  const void *aad,size_t aad_length,const void *message,size_t message_length,
  unsigned char *mac,size_t mac_length)
{
  SHA256Hash
    sha256_hash;

  size_t
    i;

  unsigned char
    full_hash[32],
    inner_hash[32],
    inner_pad[64],
    k_prime[64]={0},
    outer_pad[64];

  if ((mac == (unsigned char *) NULL) || (mac_length == 0))
    return(-1);
  if (((key == (const void *) NULL) && (key_length != 0)) ||
      ((aad == (const void *) NULL) && (aad_length != 0)) ||
      ((message == (const void *) NULL) && (message_length != 0)))
    return(-1);
  if (key_length > 64)
    ComputeSHA256Hash((const unsigned char *) key,key_length,k_prime);
  else
    (void) memcpy(k_prime,key,key_length);
  for (i=0; i < 64; i++)
  {
    inner_pad[i]=k_prime[i] ^ 0x36;
    outer_pad[i]=k_prime[i] ^ 0x5c;
  }
  InitializeSHA256Hash(&sha256_hash);
  UpdateSHA256Hash(&sha256_hash,inner_pad,64);
  if (aad_length != 0)
    UpdateSHA256Hash(&sha256_hash,(const unsigned char *) aad,aad_length);
  if (message_length != 0)
    UpdateSHA256Hash(&sha256_hash,(const unsigned char *) message,
      message_length);
  FinalizeSHA256Hash(&sha256_hash,inner_hash);
  InitializeSHA256Hash(&sha256_hash);
  UpdateSHA256Hash(&sha256_hash,outer_pad,64);
  UpdateSHA256Hash(&sha256_hash,inner_hash,32);
  FinalizeSHA256Hash(&sha256_hash,full_hash);
  (void) memcpy(mac,full_hash,(mac_length < 32) ? mac_length : 32);
  WipeDPCKey(k_prime,sizeof(k_prime));
  WipeDPCKey(inner_pad,sizeof(inner_pad));
  WipeDPCKey(outer_pad,sizeof(outer_pad));
  WipeDPCKey(inner_hash,sizeof(inner_hash));
  WipeDPCKey(full_hash,sizeof(full_hash));
  WipeDPCKey((unsigned char *) &sha256_hash,sizeof(sha256_hash));
  return(0);
}

static int ConnectPixelCacheServer(const char *hostname,const int port,
  uint64_t *session_key,ExceptionInfo *exception)
{
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  char
    *message,
    service[MagickPathExtent],
    *shared_secret;

  int
    error,
    status;

  MagickOffsetType
    count;

  SOCKET_TYPE
    client_socket;

  struct addrinfo
    hints,
    *p,
    *result;

  unsigned char
    key[DPCKeyLength],
    nonce[DPCSessionKeyLength];

  /*
    Connect to distributed pixel cache server and get session key.
  */
  *session_key=0;
  shared_secret=GetDPCSharedSecret();
  if (shared_secret == (char *) NULL)
    {
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': shared secret required",hostname);
      return(-1);
    }
#if defined(MAGICKCORE_HAVE_WINSOCK2)
  InitializeWinsock2(MagickTrue);
#endif
  (void) memset(&hints,0,sizeof(hints));
  hints.ai_family=AF_INET;
  hints.ai_socktype=SOCK_STREAM;
  (void) FormatLocaleString(service,MagickPathExtent,"%d",port);
  status=getaddrinfo(hostname,service,&hints,&result);
  if (status != 0)
    {
      shared_secret=DestroyDPCSecret(shared_secret);
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': %s",hostname,gai_strerror(status));
      return(-1);
    }
  /*
    Try each resolved address until one accepts the connection.
  */
  error=0;
  client_socket=DPC_INVALID_SOCKET;
  for (p=result; p != (struct addrinfo *) NULL; p=p->ai_next)
  {
    client_socket=socket(p->ai_family,p->ai_socktype,p->ai_protocol);
    if (client_socket == DPC_INVALID_SOCKET)
      {
        error=errno;
        continue;
      }
    if (connect(client_socket,p->ai_addr,(socklen_t) p->ai_addrlen) == 0)
      break;
    error=errno;
    CLOSE_SOCKET(client_socket);
    client_socket=DPC_INVALID_SOCKET;
  }
  freeaddrinfo(result);
  if (client_socket == DPC_INVALID_SOCKET)
    {
      shared_secret=DestroyDPCSecret(shared_secret);
      message=GetExceptionMessage(error);
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': %s",hostname,message);
      message=DestroyString(message);
      return(-1);
    }
  ConfigureDPCSocket(client_socket);
  /*
    Receive server nonce; bound the wait so a silent server cannot hang us.
  */
  (void) SetSocketReceiveTimeout(client_socket,DPCAuthTimeout);
  count=dpc_receive(client_socket,sizeof(nonce),nonce);
  (void) SetSocketReceiveTimeout(client_socket,0.0);
  if (count != (MagickOffsetType) sizeof(nonce))
    {
      shared_secret=DestroyDPCSecret(shared_secret);
      CLOSE_SOCKET(client_socket);
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': unable to receive nonce",hostname);
      return(-1);
    }
  /*
    Compute keyed hash(shared_secret,nonce) and send it back to the server.
  */
  *session_key=GenerateSessionKey(shared_secret,nonce,sizeof(nonce));
  shared_secret=DestroyDPCSecret(shared_secret);
  EncodeDPCSessionKey(*session_key,key);
  count=dpc_send(client_socket,sizeof(key),key);
  WipeDPCKey(key,sizeof(key));
  if (count != (MagickOffsetType) sizeof(key))
    {
      *session_key=0;
      CLOSE_SOCKET(client_socket);
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': authentication failed",hostname);
      return(-1);
    }
  return((int) client_socket);
#else
  magick_unreferenced(port);
  magick_unreferenced(session_key);
  (void) ThrowMagickException(exception,GetMagickModule(),MissingDelegateError,
    "DelegateLibrarySupportNotBuiltIn","distributed pixel cache '%s'",hostname);
  return(-1);
#endif
}

static char **DestroyHostList(char **hostlist,const int argc)
{
  ssize_t
    i;

  if (hostlist == (char **) NULL)
    return((char **) NULL);
  for (i=0; i < (ssize_t) argc; i++)
    if (hostlist[i] != (char *) NULL)
      hostlist[i]=DestroyString(hostlist[i]);
  return((char **) RelinquishMagickMemory(hostlist));
}

static char *GetHostname(int *port,ExceptionInfo *exception)
{
  char
    *host,
    *hosts,
    **hostlist;

  int
    argc;

  long
    value;

  size_t
    index;

  static size_t
    id = 0;

  /*
    Parse host list (e.g. 192.168.100.1:6668,192.168.100.2:6668).
  */
  *port=DPCPort;
  hosts=(char *) GetImageRegistry(StringRegistryType,"cache:hosts",exception);
  if (hosts == (char *) NULL)
    return(AcquireString(DPCHostname));
  (void) SubstituteString(&hosts,","," ");
  hostlist=StringToArgv(hosts,&argc);
  hosts=DestroyString(hosts);
  if ((hostlist == (char **) NULL) || (argc < 2))
    {
      hostlist=DestroyHostList(hostlist,argc);
      return(AcquireString(DPCHostname));
    }
  /*
    Round-robin over the hosts; the counter is shared by every thread.
  */
  if (dpc_semaphore == (SemaphoreInfo *) NULL)
    ActivateSemaphoreInfo(&dpc_semaphore);
  LockSemaphoreInfo(dpc_semaphore);
  index=(id++ % (size_t) (argc-1))+1;
  UnlockSemaphoreInfo(dpc_semaphore);
  hosts=AcquireString(hostlist[index]);
  hostlist=DestroyHostList(hostlist,argc);
  (void) SubstituteString(&hosts,":"," ");
  hostlist=StringToArgv(hosts,&argc);
  hosts=DestroyString(hosts);
  if ((hostlist == (char **) NULL) || (argc < 2))
    {
      hostlist=DestroyHostList(hostlist,argc);
      return(AcquireString(DPCHostname));
    }
  host=AcquireString(hostlist[1]);
  if ((argc > 2) && (hostlist[2] != (char *) NULL))
    {
      value=StringToLong(hostlist[2]);
      if ((value > 0) && (value <= 65535))
        *port=(int) value;
    }
  hostlist=DestroyHostList(hostlist,argc);
  return(host);
}

MagickPrivate DistributeCacheInfo *AcquireDistributeCacheInfo(
  ExceptionInfo *exception)
{
  char
    *hostname;

  DistributeCacheInfo
    *server_info;

  uint64_t
    session_key;

  /*
    Connect to the distributed pixel cache server.
  */
  server_info=(DistributeCacheInfo *) AcquireCriticalMemory(
    sizeof(*server_info));
  (void) memset(server_info,0,sizeof(*server_info));
  server_info->signature=MagickCoreSignature;
  server_info->port=0;
  hostname=GetHostname(&server_info->port,exception);
  session_key=0;
  server_info->file=ConnectPixelCacheServer(hostname,server_info->port,
    &session_key,exception);
  if (server_info->file == -1)
    server_info=DestroyDistributeCacheInfo(server_info);
  else
    {
      server_info->session_key=session_key;
      (void) CopyMagickString(server_info->hostname,hostname,MagickPathExtent);
      server_info->debug=GetLogEventMask() & CacheEvent ? MagickTrue :
        MagickFalse;
    }
  hostname=DestroyString(hostname);
  return(server_info);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   D e s t r o y D i s t r i b u t e C a c h e I n f o                       %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  DestroyDistributeCacheInfo() deallocates memory associated with an
%  DistributeCacheInfo structure.
%
%  The format of the DestroyDistributeCacheInfo method is:
%
%      DistributeCacheInfo *DestroyDistributeCacheInfo(
%        DistributeCacheInfo *server_info)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
*/
MagickPrivate DistributeCacheInfo *DestroyDistributeCacheInfo(
  DistributeCacheInfo *server_info)
{
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  if (server_info->file >= 0)
    CLOSE_SOCKET(server_info->file);
  server_info->file=(-1);
  WipeDPCKey((unsigned char *) &server_info->session_key,
    sizeof(server_info->session_key));
  server_info->signature=(~MagickCoreSignature);
  server_info=(DistributeCacheInfo *) RelinquishMagickMemory(server_info);
  return(server_info);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   D i s t r i b u t e P i x e l C a c h e S e r v e r                       %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  DistributePixelCacheServer() waits on the specified port for commands to
%  create, read, update, or destroy a pixel cache.
%
%  The format of the DistributePixelCacheServer() method is:
%
%      void DistributePixelCacheServer(const int port)
%
%  A description of each parameter follows:
%
%    o port: connect the distributed pixel cache at this port.
%
%    o exception: return any errors or warnings in this structure.
%
*/

#if !defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static inline MagickOffsetType dpc_send(SOCKET_TYPE magick_unused(file),
  const MagickSizeType magick_unused(length),
  const void *magick_restrict magick_unused(message))
{
  magick_unreferenced(file);
  magick_unreferenced(length);
  magick_unreferenced(message);
  return(-1);
}
#else
static inline MagickOffsetType dpc_send(SOCKET_TYPE file,
  const MagickSizeType length,const void *magick_restrict message)
{
  MagickOffsetType
    i;

  ssize_t
    count;

  /*
    Ensure a complete message is sent; errno is not set by Winsock, so ask
    the platform for the socket error.
  */
  for (i=0; i < (MagickOffsetType) length; )
  {
    count=(ssize_t) send(file,(const char *) message+i,(LENGTH_TYPE)
      MagickMin(length-(MagickSizeType) i,(MagickSizeType)
      MagickMaxBufferExtent),MSG_NOSIGNAL);
    if (count > 0)
      {
        i+=(MagickOffsetType) count;
        continue;
      }
    if ((count < 0) && (GetSocketError() == DPC_EINTR))
      continue;
    break;
  }
  return(i);
}
#endif

#if !defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static inline MagickOffsetType dpc_send_mac(
  SOCKET_TYPE magick_unused(file),const MagickSizeType magick_unused(length),
  const void *magick_restrict magick_unused(message),
  uint64_t magick_unused(session_key),
  const unsigned char *magick_unused(aad),const size_t magick_unused(aad_length))
{
  magick_unreferenced(file);
  magick_unreferenced(length);
  magick_unreferenced(message);
  magick_unreferenced(session_key);
  magick_unreferenced(aad);
  magick_unreferenced(aad_length);
  return(-1);
}

static inline MagickOffsetType dpc_receive_mac(
  SOCKET_TYPE magick_unused(file),const MagickSizeType magick_unused(length),
  unsigned char *magick_restrict magick_unused(message),
  uint64_t magick_unused(session_key),
  const unsigned char *magick_unused(aad),const size_t magick_unused(aad_length))
{
  magick_unreferenced(file);
  magick_unreferenced(length);
  magick_unreferenced(message);
  magick_unreferenced(session_key);
  magick_unreferenced(aad);
  magick_unreferenced(aad_length);
  return(-1);
}
#else
static int DeriveDPCKeys(const uint64_t session_key,
  unsigned char mac_key[DPCMacLength],
  unsigned char stream_key[DPCMacLength])
{
  char
    *shared_secret;

  unsigned char
    info[DPCKeyLength+1];

  int
    status;

  /*
    Derive separate MAC and encryption keys from the shared secret.
  */
  shared_secret=GetDPCSharedSecret();
  if (shared_secret == (char *) NULL)
    return(-1);
  EncodeDPCSessionKey(session_key,info);
  info[DPCKeyLength]=(unsigned char) 'm';
  status=ComputeHMACSHA256Mac(shared_secret,strlen(shared_secret),
    (const void *) NULL,0,info,sizeof(info),mac_key,DPCMacLength);
  if (status == 0)
    {
      info[DPCKeyLength]=(unsigned char) 'e';
      status=ComputeHMACSHA256Mac(shared_secret,strlen(shared_secret),
        (const void *) NULL,0,info,sizeof(info),stream_key,DPCMacLength);
    }
  shared_secret=DestroyDPCSecret(shared_secret);
  WipeDPCKey(info,sizeof(info));
  return(status);
}

static void DPCKeystream(const unsigned char *stream_key,
  const unsigned char *mac,const MagickSizeType offset,unsigned char *data,
  const size_t length)
{
  SHA256Hash
    block_hash,
    keyed_hash;

  size_t
    i,
    k;

  uint64_t
    block;

  unsigned char
    counter[8],
    keystream[32];

  /*
    XOR the payload with keystream block n = SHA-256(stream key || mac || n),
  */
  InitializeSHA256Hash(&keyed_hash);
  UpdateSHA256Hash(&keyed_hash,stream_key,DPCMacLength);
  UpdateSHA256Hash(&keyed_hash,mac,DPCMacLength);
  (void) memset(keystream,0,sizeof(keystream));
  for (i=0; i < length; i++)
  {
    size_t
      j = (size_t) ((offset+i) & 31);

    if ((i == 0) || (j == 0))
      {
        block=(uint64_t) ((offset+i) >> 5);
        for (k=0; k < sizeof(counter); k++)
          counter[k]=(unsigned char) (block >> (8*k));
        block_hash=keyed_hash;
        UpdateSHA256Hash(&block_hash,counter,sizeof(counter));
        FinalizeSHA256Hash(&block_hash,keystream);
      }
    data[i]^=keystream[j];
  }
  WipeDPCKey(keystream,sizeof(keystream));
  WipeDPCKey((unsigned char *) &block_hash,sizeof(block_hash));
  WipeDPCKey((unsigned char *) &keyed_hash,sizeof(keyed_hash));
}

static inline int mac_compare(const unsigned char *a,const unsigned char *b,
  const size_t length)
{
  size_t
    i;

  volatile unsigned char
    difference = 0;

  for (i=0; i < length; i++)
    difference|=(unsigned char) (a[i] ^ b[i]);
  return(difference == 0 ? 0 : -1);
}

static inline MagickOffsetType dpc_send_mac(SOCKET_TYPE file,
  const MagickSizeType length,const void *magick_restrict message,
  uint64_t session_key,const unsigned char *aad,const size_t aad_length)
{
  const unsigned char
    *p = (const unsigned char *) message;

  MagickOffsetType
    status;

  MagickSizeType
    offset;

  unsigned char
    mac[DPCMacLength],
    mac_key[DPCMacLength],
    scratch[DPCScratchExtent],
    stream_key[DPCMacLength];

  /*
    Authenticate the request header (aad) plus plaintext, then encrypt the
    plaintext before sending.  Binding the header stops a captured payload
    from being replayed against a different region, length, or command.
  */
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  if ((DeriveDPCKeys(session_key,mac_key,stream_key) != 0) ||
      (ComputeHMACSHA256Mac(mac_key,sizeof(mac_key),aad,aad_length,message,
        (size_t) length,mac,sizeof(mac)) != 0))
    {
      WipeDPCKey(mac_key,sizeof(mac_key));
      WipeDPCKey(stream_key,sizeof(stream_key));
      return(-1);
    }
  WipeDPCKey(mac_key,sizeof(mac_key));
  status=dpc_send(file,sizeof(mac),mac);
  if (status != (MagickOffsetType) sizeof(mac))
    {
      WipeDPCKey(stream_key,sizeof(stream_key));
      return(-1);
    }
  for (offset=0; offset < length; )
  {
    size_t
      chunk = (size_t) MagickMin(length-offset,(MagickSizeType)
        sizeof(scratch));

    (void) memcpy(scratch,p+offset,chunk);
    DPCKeystream(stream_key,mac,offset,scratch,chunk);
    status=dpc_send(file,(MagickSizeType) chunk,scratch);
    if (status != (MagickOffsetType) chunk)
      break;
    offset+=(MagickSizeType) chunk;
  }
  WipeDPCKey(stream_key,sizeof(stream_key));
  WipeDPCKey(scratch,sizeof(scratch));
  if (offset != length)
    return(-1);
  return((MagickOffsetType) length);
}

static inline MagickOffsetType dpc_receive_mac(SOCKET_TYPE file,
  const MagickSizeType length,unsigned char *magick_restrict message,
  uint64_t session_key,const unsigned char *aad,const size_t aad_length)
{
  MagickOffsetType
    count;

  unsigned char
    expected_mac[DPCMacLength],
    mac_key[DPCMacLength],
    received_mac[DPCMacLength],
    stream_key[DPCMacLength];

  int
    status;

  /*
    Decrypt the payload and verify its MAC before the caller uses it.
  */
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  count=dpc_receive(file,sizeof(received_mac),received_mac);
  if (count != (MagickOffsetType) sizeof(received_mac))
    return(-1);
  count=dpc_receive(file,length,message);
  if (count != (MagickOffsetType) length)
    return(count);
  status=DeriveDPCKeys(session_key,mac_key,stream_key);
  if (status == 0)
    {
      DPCKeystream(stream_key,received_mac,0,message,(size_t) length);
      status=ComputeHMACSHA256Mac(mac_key,sizeof(mac_key),aad,aad_length,
        message,(size_t) length,expected_mac,sizeof(expected_mac));
    }
  WipeDPCKey(mac_key,sizeof(mac_key));
  WipeDPCKey(stream_key,sizeof(stream_key));
  if ((status != 0) ||
      (mac_compare(received_mac,expected_mac,sizeof(expected_mac)) != 0))
    {
      /*
        Do not leave unauthenticated bytes in the caller's buffer.
      */
      (void) memset(message,0,(size_t) length);
      return(-1);
    }
  return(count);
}
#endif

#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static MagickBooleanType DestroyDistributeCache(SplayTreeInfo *registry,
  const uint64_t session_key)
{
  MagickAddressType
    key = (MagickAddressType) session_key;

  /*
    Destroy distributed pixel cache.
  */
  return(DeleteNodeFromSplayTree(registry,(const void *) key));
}

static MagickBooleanType OpenDistributeCache(SplayTreeInfo *registry,
  SOCKET_TYPE file,const uint64_t session_key,ExceptionInfo *exception)
{
  Image
    *image;

  MagickAddressType
    key = (MagickAddressType) session_key;

  MagickBooleanType
    status;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  unsigned char
    message[MagickPathExtent],
    *p;

  /*
    Open distributed pixel cache.
  */
  image=AcquireImage((ImageInfo *) NULL);
  if (image == (Image *) NULL)
    return(MagickFalse);
  length=sizeof(image->storage_class)+sizeof(image->colorspace)+
    sizeof(image->channels)+sizeof(image->columns)+sizeof(image->rows);
  count=dpc_receive(file,length,message);
  if (count != (MagickOffsetType) length)
    {
      image=DestroyImage(image);
      return(MagickFalse);
    }
  /*
    Deserialize the image attributes.
  */
  p=message;
  (void) memcpy(&image->storage_class,p,sizeof(image->storage_class));
  p+=(ptrdiff_t) sizeof(image->storage_class);
  (void) memcpy(&image->colorspace,p,sizeof(image->colorspace));
  p+=(ptrdiff_t) sizeof(image->colorspace);
  (void) memcpy(&image->channels,p,sizeof(image->channels));
  p+=(ptrdiff_t) sizeof(image->channels);
  (void) memcpy(&image->columns,p,sizeof(image->columns));
  p+=(ptrdiff_t) sizeof(image->columns);
  (void) memcpy(&image->rows,p,sizeof(image->rows));
  p+=(ptrdiff_t) sizeof(image->rows);
  /*
    Reject attributes no legitimate client sends.
  */
  if ((image->columns == 0) || (image->rows == 0) ||
      ((image->storage_class != DirectClass) &&
       (image->storage_class != PseudoClass)))
    {
      image=DestroyImage(image);
      return(MagickFalse);
    }
  if (SyncImagePixelCache(image,exception) == MagickFalse)
    {
      image=DestroyImage(image);
      return(MagickFalse);
    }
  status=AddValueToSplayTree(registry,(const void *) key,image);
  if (status == MagickFalse)
    {
      image=DestroyImage(image);
      return(MagickFalse);
    }
  return(status);
}

static inline MagickBooleanType ValidateDistributedPixelCache(
  const RectangleInfo *region,const size_t per_pixel,
  const MagickSizeType length)
{
  size_t
    extent = 0,
    pixels = 0;

  if (HeapOverflowSanityCheckGetSize(region->width,region->height,&pixels) != MagickFalse)
    return(MagickFalse);
  if (HeapOverflowSanityCheckGetSize(pixels,per_pixel,&extent) != MagickFalse)
    return(MagickFalse);
  /*
    Clients always transfer exactly width*height elements.
  */
  if (length != (MagickSizeType) extent)
    return(MagickFalse);
  return(MagickTrue);
}

static MagickBooleanType ReceiveDistributeCacheRegion(SOCKET_TYPE file,
  const unsigned char command,const size_t per_pixel,RectangleInfo *region,
  MagickSizeType *length,unsigned char *aad,size_t *aad_length)
{
  MagickOffsetType
    count;

  size_t
    extent;

  unsigned char
    message[MagickPathExtent],
    *p;

  /*
    Receive and validate a region request; return it as associated data.
  */
  extent=sizeof(region->width)+sizeof(region->height)+sizeof(region->x)+
    sizeof(region->y)+sizeof(*length);
  if ((extent+1) > DPCAADExtent)
    return(MagickFalse);
  count=dpc_receive(file,(MagickSizeType) extent,message);
  if (count != (MagickOffsetType) extent)
    return(MagickFalse);
  p=message;
  (void) memcpy(&region->width,p,sizeof(region->width));
  p+=(ptrdiff_t) sizeof(region->width);
  (void) memcpy(&region->height,p,sizeof(region->height));
  p+=(ptrdiff_t) sizeof(region->height);
  (void) memcpy(&region->x,p,sizeof(region->x));
  p+=(ptrdiff_t) sizeof(region->x);
  (void) memcpy(&region->y,p,sizeof(region->y));
  p+=(ptrdiff_t) sizeof(region->y);
  (void) memcpy(length,p,sizeof(*length));
  if (ValidateDistributedPixelCache(region,per_pixel,*length) == MagickFalse)
    return(MagickFalse);
  aad[0]=command;
  (void) memcpy(aad+1,message,extent);
  *aad_length=extent+1;
  return(MagickTrue);
}

static MagickBooleanType ReadDistributeCacheIndexes(SplayTreeInfo *registry,
  SOCKET_TYPE file,const uint64_t session_key,ExceptionInfo *exception)
{
  const IndexPacket
    *indexes;

  const PixelPacket
    *p;

  Image
    *image;

  MagickAddressType
    key = (MagickAddressType) session_key;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  RectangleInfo
    region;

  size_t
    aad_length;

  unsigned char
    aad[DPCAADExtent];

  /*
    Read distributed pixel cache indexes.
  */
  image=(Image *) GetValueFromSplayTree(registry,(const void *) key);
  if (image == (Image *) NULL)
    return(MagickFalse);
  if (ReceiveDistributeCacheRegion(file,'R',sizeof(IndexPacket),&region,
        &length,aad,&aad_length) == MagickFalse)
    return(MagickFalse);
  p=GetVirtualPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (p == (const PixelPacket *) NULL)
    return(MagickFalse);
  indexes=GetVirtualIndexQueue(image);
  if (indexes == (const IndexPacket *) NULL)
    return(MagickFalse);
  count=dpc_send_mac(file,length,indexes,session_key,aad,aad_length);
  if (count != (MagickOffsetType) length)
    return(MagickFalse);
  return(MagickTrue);
}

static MagickBooleanType ReadDistributeCachePixels(SplayTreeInfo *registry,
  SOCKET_TYPE file,const uint64_t session_key,ExceptionInfo *exception)
{
  const PixelPacket
    *p;

  Image
    *image;

  MagickAddressType
    key = (MagickAddressType) session_key;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  RectangleInfo
    region;

  size_t
    aad_length;

  unsigned char
    aad[DPCAADExtent];

  /*
    Read distributed pixel cache pixels.
  */
  image=(Image *) GetValueFromSplayTree(registry,(const void *) key);
  if (image == (Image *) NULL)
    return(MagickFalse);
  if (ReceiveDistributeCacheRegion(file,'r',sizeof(PixelPacket),&region,
        &length,aad,&aad_length) == MagickFalse)
    return(MagickFalse);
  p=GetVirtualPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (p == (const PixelPacket *) NULL)
    return(MagickFalse);
  count=dpc_send_mac(file,length,p,session_key,aad,aad_length);
  if (count != (MagickOffsetType) length)
    return(MagickFalse);
  return(MagickTrue);
}

static void *RelinquishImageRegistry(void *image)
{
  return((void *) DestroyImageList((Image *) image));
}

static MagickBooleanType WriteDistributeCacheIndexes(SplayTreeInfo *registry,
  SOCKET_TYPE file,const uint64_t session_key,ExceptionInfo *exception)
{
  Image
    *image;

  IndexPacket
    *indexes;

  MagickAddressType
    key = (MagickAddressType) session_key;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  PixelPacket
    *q;

  RectangleInfo
    region;

  size_t
    aad_length;

  unsigned char
    aad[DPCAADExtent];

  /*
    Write distributed pixel cache indexes.
  */
  image=(Image *) GetValueFromSplayTree(registry,(const void *) key);
  if (image == (Image *) NULL)
    return(MagickFalse);
  if (ReceiveDistributeCacheRegion(file,'W',sizeof(IndexPacket),&region,
        &length,aad,&aad_length) == MagickFalse)
    return(MagickFalse);
  q=GetAuthenticPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (q == (PixelPacket *) NULL)
    return(MagickFalse);
  /*
    DirectClass non-CMYK images have no index channel: refuse rather than
    receive into a NULL pointer.
  */
  indexes=GetAuthenticIndexQueue(image);
  if (indexes == (IndexPacket *) NULL)
    return(MagickFalse);
  count=dpc_receive_mac(file,length,(unsigned char *) indexes,session_key,aad,
    aad_length);
  if (count != (MagickOffsetType) length)
    return(MagickFalse);
  return(SyncAuthenticPixels(image,exception));
}

static MagickBooleanType WriteDistributeCachePixels(SplayTreeInfo *registry,
  SOCKET_TYPE file,const uint64_t session_key,ExceptionInfo *exception)
{
  Image
    *image;

  MagickAddressType
    key = (MagickAddressType) session_key;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  PixelPacket
    *q;

  RectangleInfo
    region;

  size_t
    aad_length;

  unsigned char
    aad[DPCAADExtent];

  /*
    Write distributed pixel cache pixels.
  */
  image=(Image *) GetValueFromSplayTree(registry,(const void *) key);
  if (image == (Image *) NULL)
    return(MagickFalse);
  if (ReceiveDistributeCacheRegion(file,'w',sizeof(PixelPacket),&region,
        &length,aad,&aad_length) == MagickFalse)
    return(MagickFalse);
  q=GetAuthenticPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (q == (PixelPacket *) NULL)
    return(MagickFalse);
  count=dpc_receive_mac(file,length,(unsigned char *) q,session_key,aad,
    aad_length);
  if (count != (MagickOffsetType) length)
    return(MagickFalse);
  return(SyncAuthenticPixels(image,exception));
}

static HANDLER_RETURN_TYPE DistributePixelCacheClient(void *socket_arg)
{
  char
    *shared_secret;

  ExceptionInfo
    *exception;

  MagickBooleanType
    replied,
    status = MagickFalse;

  MagickOffsetType
    count;

  RandomInfo
    *random_info;

  SOCKET_TYPE
    client_socket,
    *client_socket_ptr = (SOCKET_TYPE *) socket_arg;

  SplayTreeInfo
    *registry;

  StringInfo
    *entropy;

  uint64_t
    session_key;

  unsigned char
    command,
    key[DPCKeyLength],
    nonce[DPCSessionKeyLength];

  /*
    Load shared secret.  Never call ThrowFatalException here: a worker thread
    must not be able to terminate the whole server.
  */
  client_socket=(*client_socket_ptr);
  client_socket_ptr=(SOCKET_TYPE *) RelinquishMagickMemory(client_socket_ptr);
  shared_secret=GetDPCSharedSecret();
  if (shared_secret == (char *) NULL)
    {
      CLOSE_SOCKET(client_socket);
      return(HANDLER_RETURN_VALUE);
    }
  /*
    Generate random nonce.
  */
  random_info=AcquireRandomInfo();
  entropy=GetRandomKey(random_info,sizeof(nonce));
  (void) memcpy(nonce,GetStringInfoDatum(entropy),sizeof(nonce));
  entropy=DestroyStringInfo(entropy);
  random_info=DestroyRandomInfo(random_info);
  /*
    Derive session key.
  */
  session_key=GenerateSessionKey(shared_secret,nonce,sizeof(nonce));
  shared_secret=DestroyDPCSecret(shared_secret);
  /*
    Send nonce to client.
  */
  count=dpc_send(client_socket,sizeof(nonce),nonce);
  if (count != (MagickOffsetType) sizeof(nonce))
    {
      WipeDPCKey((unsigned char *) &session_key,sizeof(session_key));
      CLOSE_SOCKET(client_socket);
      return(HANDLER_RETURN_VALUE);
    }
  /*
    Receive client's keyed hash.
  */
  count=dpc_receive_deadline(client_socket,sizeof(key),key,(double)
    time((time_t *) NULL)+DPCAuthTimeout);
  if ((count != (MagickOffsetType) sizeof(key)) ||
      (IsDPCSessionKeyEqual(DecodeDPCSessionKey(key),session_key) == MagickFalse))
    {
      WipeDPCKey((unsigned char *) &session_key,sizeof(session_key));
      CLOSE_SOCKET(client_socket);
      return(HANDLER_RETURN_VALUE);
    }
  exception=AcquireExceptionInfo();
  registry=NewSplayTree((int (*)(const void *,const void *)) NULL,
    (void *(*)(void *)) NULL,RelinquishImageRegistry);
  /*
    Command loop.
  */
  for (replied=MagickFalse; ; )
  {
    replied=MagickFalse;
    /*
      Each command must echo the authenticated session key.
    */
    count=dpc_receive_deadline(client_socket,1,&command,(double)
      time((time_t *) NULL)+DPCCommandTimeout);
    if (count <= 0)
      {
        status=MagickFalse;
        break;
      }
    count=dpc_receive_deadline(client_socket,sizeof(key),key,(double)
      time((time_t *) NULL)+DPCCommandTimeout);
    if ((count != (MagickOffsetType) sizeof(key)) ||
        (IsDPCSessionKeyEqual(DecodeDPCSessionKey(key),session_key) == MagickFalse))
      {
        status=MagickFalse;
        break;
      }
    switch (command)
    {
      case 'o':
      {
        status=OpenDistributeCache(registry,client_socket,session_key,
          exception);
        (void) dpc_send(client_socket,sizeof(status),&status);
        replied=MagickTrue;
        break;
      }
      case 'r':
      {
        status=ReadDistributeCachePixels(registry,client_socket,session_key,
          exception);
        break;
      }
      case 'R':
      {
        status=ReadDistributeCacheIndexes(registry,client_socket,session_key,
          exception);
        break;
      }
      case 'w':
      {
        status=WriteDistributeCachePixels(registry,client_socket,session_key,
          exception);
        break;
      }
      case 'W':
      {
        status=WriteDistributeCacheIndexes(registry,client_socket,session_key,
          exception);
        break;
      }
      case 'd':
      {
        status=DestroyDistributeCache(registry,session_key);
        break;
      }
      default:
      {
        /*
          Unknown command: the stream is out of sync, drop the client.
        */
        status=MagickFalse;
        break;
      }
    }
    if ((status == MagickFalse) || (command == 'd'))
      break;
  }
  if (replied == MagickFalse)
    (void) dpc_send(client_socket,sizeof(status),&status);
  WipeDPCKey((unsigned char *) &session_key,sizeof(session_key));
  CLOSE_SOCKET(client_socket);
  exception=DestroyExceptionInfo(exception);
  registry=DestroySplayTree(registry);
  return(HANDLER_RETURN_VALUE);
}
#endif

#if !defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
MagickExport void DistributePixelCacheServer(const int magick_unused(port),
  ExceptionInfo *magick_unused(exception))
{
  magick_unreferenced(port);
  magick_unreferenced(exception);
  ThrowFatalException(MissingDelegateError,"DelegateLibrarySupportNotBuiltIn");
}
#else
MagickExport void DistributePixelCacheServer(const int port,
  ExceptionInfo *exception)
{
  char
    service[MagickPathExtent],
    *shared_secret;

  int
    status;

#if defined(MAGICKCORE_HAVE_WINSOCK2)
  DWORD
    threadID;

  HANDLE
    thread;
#elif defined(MAGICKCORE_THREAD_SUPPORT)
  pthread_attr_t
    attributes;

  pthread_t
    thread_id;
#else
#  error "distributed pixel cache server requires Winsock2 or POSIX threads"
#endif

  SOCKET_TYPE
    server_socket;

  struct addrinfo
    *p;

  struct addrinfo
    hint,
    *result;

  struct sockaddr_in
    address;

  /*
    Launch distributed pixel cache server.
  */
  assert(exception != (ExceptionInfo *) NULL);
  assert(exception->signature == MagickCoreSignature);
  magick_unreferenced(exception);
  /*
    Fail fast in the main thread when no shared secret is configured.
  */
  shared_secret=GetDPCSharedSecret();
  if (shared_secret == (char *) NULL)
    ThrowFatalException(CacheFatalError,"shared secret required");
  shared_secret=DestroyDPCSecret(shared_secret);
#if defined(MAGICKCORE_HAVE_WINSOCK2)
  InitializeWinsock2(MagickFalse);
#endif
  (void) memset(&hint,0,sizeof(hint));
  hint.ai_family=AF_INET;
  hint.ai_socktype=SOCK_STREAM;
  hint.ai_flags=AI_PASSIVE;
  (void) FormatLocaleString(service,MagickPathExtent,"%d",port);
  status=getaddrinfo((const char *) NULL,service,&hint,&result);
  if (status != 0)
    ThrowFatalException(CacheFatalError,"UnableToListen");
  server_socket=DPC_INVALID_SOCKET;
  for (p=result; p != (struct addrinfo *) NULL; p=p->ai_next)
  {
    int
      one = 1;

    server_socket=socket(p->ai_family,p->ai_socktype,p->ai_protocol);
    if (server_socket == DPC_INVALID_SOCKET)
      continue;
#if defined(MAGICKCORE_HAVE_WINSOCK2)
    /*
      On Windows SO_REUSEADDR lets another process bind the same port and
      steal connections; demand exclusive use instead.
    */
    status=setsockopt(server_socket,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,
      (char *) &one,(socklen_t) sizeof(one));
#else
    status=setsockopt(server_socket,SOL_SOCKET,SO_REUSEADDR,(char *) &one,
      (socklen_t) sizeof(one));
#endif
    if (status == -1)
      {
        CLOSE_SOCKET(server_socket);
        server_socket=DPC_INVALID_SOCKET;
        continue;
      }
    status=bind(server_socket,p->ai_addr,(socklen_t) p->ai_addrlen);
    if (status == -1)
      {
        CLOSE_SOCKET(server_socket);
        server_socket=DPC_INVALID_SOCKET;
        continue;
      }
    break;
  }
  freeaddrinfo(result);
  if (server_socket == DPC_INVALID_SOCKET)
    ThrowFatalException(CacheFatalError,"UnableToBind");
  status=listen(server_socket,DPCPendingConnections);
  if (status != 0)
    ThrowFatalException(CacheFatalError,"UnableToListen");
#if !defined(MAGICKCORE_HAVE_WINSOCK2)
  pthread_attr_init(&attributes);
  pthread_attr_setdetachstate(&attributes,PTHREAD_CREATE_DETACHED);
#endif
  for ( ; ; )
  {
    SOCKET_TYPE
     *client_socket_ptr;

    socklen_t
      length = (socklen_t) sizeof(address);

    client_socket_ptr=(SOCKET_TYPE *) AcquireMagickMemory(sizeof(SOCKET_TYPE));
    if (client_socket_ptr == (SOCKET_TYPE *) NULL)
      continue;  /* skip connection */
    *client_socket_ptr=accept(server_socket,(struct sockaddr *) &address,
      &length);
    if (*client_socket_ptr == DPC_INVALID_SOCKET)
      {
        client_socket_ptr=(SOCKET_TYPE *) RelinquishMagickMemory(
          client_socket_ptr);
        continue;
      }
    status=SetSocketReceiveTimeout(*client_socket_ptr,DPCIOTimeout);
    ConfigureDPCSocket(*client_socket_ptr);
    if (status == -1)
      {
        CLOSE_SOCKET(*client_socket_ptr);
        client_socket_ptr=(SOCKET_TYPE *) RelinquishMagickMemory(
          client_socket_ptr);
        continue;
      }
#if defined(MAGICKCORE_HAVE_WINSOCK2)
    thread=CreateThread((LPSECURITY_ATTRIBUTES) NULL,0,
      DistributePixelCacheClient,(void *) client_socket_ptr,0,&threadID);
    if (thread == (HANDLE) NULL)
      {
        CLOSE_SOCKET(*client_socket_ptr);
        client_socket_ptr=(SOCKET_TYPE *) RelinquishMagickMemory(
          client_socket_ptr);
        continue;
      }
    (void) CloseHandle(thread);  /* detach: do not leak a handle per client */
#else
    status=pthread_create(&thread_id,&attributes,DistributePixelCacheClient,
      (void *) client_socket_ptr);
    if (status != 0)
      {
        CLOSE_SOCKET(*client_socket_ptr);
        client_socket_ptr=(SOCKET_TYPE *) RelinquishMagickMemory(
          client_socket_ptr);
        continue;
      }
#endif
  }
}
#endif

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   G e t D i s t r i b u t e C a c h e F i l e                               %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  GetDistributeCacheFile() returns the file associated with this
%  DistributeCacheInfo structure.
%
%  The format of the GetDistributeCacheFile method is:
%
%      int GetDistributeCacheFile(const DistributeCacheInfo *server_info)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
*/
MagickPrivate int GetDistributeCacheFile(const DistributeCacheInfo *server_info)
{
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  return(server_info->file);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   G e t D i s t r i b u t e C a c h e H o s t n a m e                       %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  GetDistributeCacheHostname() returns the hostname associated with this
%  DistributeCacheInfo structure.
%
%  The format of the GetDistributeCacheHostname method is:
%
%      const char *GetDistributeCacheHostname(
%        const DistributeCacheInfo *server_info)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
*/
MagickPrivate const char *GetDistributeCacheHostname(
  const DistributeCacheInfo *server_info)
{
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  return(server_info->hostname);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   G e t D i s t r i b u t e C a c h e P o r t                               %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  GetDistributeCachePort() returns the port associated with this
%  DistributeCacheInfo structure.
%
%  The format of the GetDistributeCachePort method is:
%
%      int GetDistributeCachePort(const DistributeCacheInfo *server_info)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
*/
MagickPrivate int GetDistributeCachePort(const DistributeCacheInfo *server_info)
{
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  return(server_info->port);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   O p e n D i s t r i b u t e P i x e l C a c h e                           %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  OpenDistributePixelCache() opens a pixel cache on a remote server.
%
%  The format of the OpenDistributePixelCache method is:
%
%      MagickBooleanType *OpenDistributePixelCache(
%        DistributeCacheInfo *server_info,Image *image)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
%    o image: the image.
%
*/
static size_t BuildDistributeCacheRequest(const unsigned char command,
  const uint64_t session_key,const RectangleInfo *region,
  const MagickSizeType length,unsigned char *message,unsigned char *aad,
  size_t *aad_length)
{
  unsigned char
    *header,
    *p;

  /*
    Serialize command, session key, and region; the command and region (not
    the key) also form the associated data covered by the payload MAC.
  */
  p=message;
  *p++=command;
  EncodeDPCSessionKey(session_key,p);
  p+=(ptrdiff_t) DPCKeyLength;
  header=p;
  (void) memcpy(p,&region->width,sizeof(region->width));
  p+=(ptrdiff_t) sizeof(region->width);
  (void) memcpy(p,&region->height,sizeof(region->height));
  p+=(ptrdiff_t) sizeof(region->height);
  (void) memcpy(p,&region->x,sizeof(region->x));
  p+=(ptrdiff_t) sizeof(region->x);
  (void) memcpy(p,&region->y,sizeof(region->y));
  p+=(ptrdiff_t) sizeof(region->y);
  (void) memcpy(p,&length,sizeof(length));
  p+=(ptrdiff_t) sizeof(length);
  aad[0]=command;
  (void) memcpy(aad+1,header,(size_t) (p-header));
  *aad_length=(size_t) (p-header)+1;
  return((size_t) (p-message));
}

MagickPrivate MagickBooleanType OpenDistributePixelCache(
  DistributeCacheInfo *server_info,Image *image)
{
  MagickBooleanType
    status;

  MagickOffsetType
    count;

  unsigned char
    message[MagickPathExtent],
    *p;

  /*
    Open distributed pixel cache.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(image != (Image *) NULL);
  assert(image->signature == MagickCoreSignature);
  p=message;
  *p++='o';  /* open */
  /*
    Serialize image attributes (see ValidatePixelCacheMorphology()).
  */
  EncodeDPCSessionKey(server_info->session_key,p);
  p+=(ptrdiff_t) DPCKeyLength;
  (void) memcpy(p,&image->storage_class,sizeof(image->storage_class));
  p+=(ptrdiff_t) sizeof(image->storage_class);
  (void) memcpy(p,&image->colorspace,sizeof(image->colorspace));
  p+=(ptrdiff_t) sizeof(image->colorspace);
  (void) memcpy(p,&image->channels,sizeof(image->channels));
  p+=(ptrdiff_t) sizeof(image->channels);
  (void) memcpy(p,&image->columns,sizeof(image->columns));
  p+=(ptrdiff_t) sizeof(image->columns);
  (void) memcpy(p,&image->rows,sizeof(image->rows));
  p+=(ptrdiff_t) sizeof(image->rows);
  count=dpc_send(server_info->file,p-message,message);
  if (count != (MagickOffsetType) (p-message))
    return(MagickFalse);
  status=MagickFalse;
  count=dpc_receive(server_info->file,sizeof(status),(unsigned char *) &status);
  if (count != (MagickOffsetType) sizeof(status))
    return(MagickFalse);
  return(status);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   R e a d D i s t r i b u t e P i x e l C a c h e I n d e x e s             %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  ReadDistributePixelCacheIndexes() reads indexes from the specified region
%  of the distributed pixel cache.
%
%  The format of the ReadDistributePixelCacheIndexes method is:
%
%      MagickOffsetType ReadDistributePixelCacheIndexes(
%        DistributeCacheInfo *server_info,const RectangleInfo *region,
%        const MagickSizeType length,unsigned char *indexes)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
%    o image: the image.
%
%    o region: read the indexes from this region of the image.
%
%    o length: the length in bytes of the indexes.
%
%    o indexes: read these indexes from the pixel cache.
%
*/
MagickPrivate MagickOffsetType ReadDistributePixelCacheIndexes(
  DistributeCacheInfo *server_info,const RectangleInfo *region,
  const MagickSizeType length,unsigned char *indexes)
{
  MagickOffsetType
    count;

  size_t
    aad_length,
    extent;

  unsigned char
    aad[DPCAADExtent],
    message[MagickPathExtent];

  /*
    Read distributed pixel cache indexes.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(indexes != (unsigned char *) NULL);
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  extent=BuildDistributeCacheRequest('R',server_info->session_key,region,
    length,message,aad,&aad_length);
  count=dpc_send(server_info->file,(MagickSizeType) extent,message);
  if (count != (MagickOffsetType) extent)
    return(-1);
  return(dpc_receive_mac(server_info->file,length,indexes,
    server_info->session_key,aad,aad_length));
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   R e a d D i s t r i b u t e P i x e l C a c h e P i x e l s               %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  ReadDistributePixelCachePixels() reads pixels from the specified region of
%  the distributed pixel cache.
%
%  The format of the ReadDistributePixelCachePixels method is:
%
%      MagickOffsetType ReadDistributePixelCachePixels(
%        DistributeCacheInfo *server_info,const RectangleInfo *region,
%        const MagickSizeType length,unsigned char *magick_restrict pixels)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
%    o image: the image.
%
%    o region: read the pixels from this region of the image.
%
%    o length: the length in bytes of the pixels.
%
%    o pixels: read these pixels from the pixel cache.
%
*/
MagickPrivate MagickOffsetType ReadDistributePixelCachePixels(
  DistributeCacheInfo *server_info,const RectangleInfo *region,
  const MagickSizeType length,unsigned char *magick_restrict pixels)
{
  MagickOffsetType
    count;

  size_t
    aad_length,
    extent;

  unsigned char
    aad[DPCAADExtent],
    message[MagickPathExtent];

  /*
    Read distributed pixel cache pixels.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(pixels != (unsigned char *) NULL);
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  extent=BuildDistributeCacheRequest('r',server_info->session_key,region,
    length,message,aad,&aad_length);
  count=dpc_send(server_info->file,(MagickSizeType) extent,message);
  if (count != (MagickOffsetType) extent)
    return(-1);
  return(dpc_receive_mac(server_info->file,length,pixels,
    server_info->session_key,aad,aad_length));
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   R e l i n q u i s h D i s t r i b u t e P i x e l C a c h e               %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  RelinquishDistributePixelCache() frees resources acquired with
%  OpenDistributePixelCache().
%
%  The format of the RelinquishDistributePixelCache method is:
%
%      MagickBooleanType RelinquishDistributePixelCache(
%        DistributeCacheInfo *server_info)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
*/
MagickPrivate MagickBooleanType RelinquishDistributePixelCache(
  DistributeCacheInfo *server_info)
{
  MagickBooleanType
    status;

  MagickOffsetType
    count;

  unsigned char
    message[MagickPathExtent],
    *p;

  /*
    Delete distributed pixel cache.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  p=message;
  *p++='d';
  EncodeDPCSessionKey(server_info->session_key,p);
  p+=(ptrdiff_t) DPCKeyLength;
  count=dpc_send(server_info->file,p-message,message);
  if (count != (MagickOffsetType) (p-message))
    return(MagickFalse);
  status=MagickFalse;
  count=dpc_receive(server_info->file,sizeof(status),(unsigned char *) &status);
  if (count != (MagickOffsetType) sizeof(status))
    return(MagickFalse);
  return(status);
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   W r i t e D i s t r i b u t e P i x e l C a c h e I n d e x e s           %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  WriteDistributePixelCacheIndexes() writes image indexes to the specified
%  region of the distributed pixel cache.
%
%  The format of the WriteDistributePixelCacheIndexes method is:
%
%      MagickOffsetType WriteDistributePixelCacheIndexes(
%        DistributeCacheInfo *server_info,const RectangleInfo *region,
%        const MagickSizeType length,const unsigned char *indexes)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
%    o image: the image.
%
%    o region: write the indexes to this region of the image.
%
%    o length: the length in bytes of the indexes.
%
%    o indexes: write these indexes to the pixel cache.
%
*/
MagickPrivate MagickOffsetType WriteDistributePixelCacheIndexes(
  DistributeCacheInfo *server_info,const RectangleInfo *region,
  const MagickSizeType length,const unsigned char *indexes)
{
  MagickOffsetType
    count;

  size_t
    aad_length,
    extent;

  unsigned char
    aad[DPCAADExtent],
    message[MagickPathExtent];

  /*
    Write distributed pixel cache indexes.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(indexes != (unsigned char *) NULL);
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  extent=BuildDistributeCacheRequest('W',server_info->session_key,region,
    length,message,aad,&aad_length);
  count=dpc_send(server_info->file,(MagickSizeType) extent,message);
  if (count != (MagickOffsetType) extent)
    return(-1);
  return(dpc_send_mac(server_info->file,length,indexes,
    server_info->session_key,aad,aad_length));
}

/*
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%                                                                             %
%                                                                             %
%                                                                             %
+   W r i t e D i s t r i b u t e P i x e l C a c h e P i x e l s             %
%                                                                             %
%                                                                             %
%                                                                             %
%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%
%
%  WriteDistributePixelCachePixels() writes image pixels to the specified
%  region of the distributed pixel cache.
%
%  The format of the WriteDistributePixelCachePixels method is:
%
%      MagickBooleanType WriteDistributePixelCachePixels(
%        DistributeCacheInfo *server_info,const RectangleInfo *region,
%        const MagickSizeType length,
%        const unsigned char *magick_restrict pixels)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
%
%    o image: the image.
%
%    o region: write the pixels to this region of the image.
%
%    o length: the length in bytes of the pixels.
%
%    o pixels: write these pixels to the pixel cache.
%
*/
MagickPrivate MagickOffsetType WriteDistributePixelCachePixels(
  DistributeCacheInfo *server_info,const RectangleInfo *region,
  const MagickSizeType length,const unsigned char *magick_restrict pixels)
{
  MagickOffsetType
    count;

  size_t
    aad_length,
    extent;

  unsigned char
    aad[DPCAADExtent],
    message[MagickPathExtent];

  /*
    Write distributed pixel cache pixels.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(pixels != (const unsigned char *) NULL);
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  extent=BuildDistributeCacheRequest('w',server_info->session_key,region,
    length,message,aad,&aad_length);
  count=dpc_send(server_info->file,(MagickSizeType) extent,message);
  if (count != (MagickOffsetType) extent)
    return(-1);
  return(dpc_send_mac(server_info->file,length,pixels,
    server_info->session_key,aad,aad_length));
}
