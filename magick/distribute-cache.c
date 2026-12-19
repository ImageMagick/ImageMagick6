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
% Wire protocol (version 3, not compatible with earlier releases):
%
%   handshake   server -> client   magic[8] nonce[32] morphology[8]
%               client -> server   magic[8] nonce[32] morphology[8] Ya[32]
%               server -> client   Yb[32] proof[32]
%               client -> server   proof[32]
%
%     The handshake is a password-authenticated key exchange (CPace over
%     X25519).  Both hellos form the session id.  The shared secret and the
%     session id are hashed to a point G on Curve25519 (Elligator 2); each
%     side picks a random scalar y, sends Y = y*G, and computes K = y*Y'.
%     Only a peer that knows the secret arrives at the same K.  Each proof is
%     HMAC-SHA256 keyed from K over the whole transcript, and four session
%     keys (a MAC key and a stream key for each direction) are derived the
%     same way.  Nothing on the wire lets an eavesdropper test guesses of the
%     secret offline; an active attacker can test one guess per connection.
%
%   request     client -> server   command[1] argument[5][8] tag[32]
%   reply       server -> client   command[1] status[1] tag[32]
%   pixels      either direction   ciphertext[length] tag[32]
%
%     Integers are 64-bit little-endian.  Every frame is authenticated with
%     HMAC-SHA256 over a per-direction sequence number, the frame type, its
%     length, and its content; pixels are encrypted before they are
%     authenticated and are bound to the request they belong to.  A frame
%     that is forged, altered, replayed, reordered, or reflected is rejected
%     and the connection is dropped.  The server answers every request: an
%     open, write, or destroy with a reply, a read with pixels (or a reply if
%     it fails).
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
#include "magick/log.h"
#include "magick/memory_.h"
#include "magick/nt-base-private.h"
#include "magick/policy.h"
#include "magick/random_.h"
#include "magick/registry.h"
#include "magick/semaphore.h"
#include "magick/string_.h"
#include "magick/string-private.h"
#include "magick/thread_.h"
#include "magick/utility.h"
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
#endif

/*
  Define declarations.
*/
#define DPCAcceptDelay  50  /* milliseconds; back off when accept() fails */
#define DPCAuthTimeout  5.0  /* seconds; deadline for each handshake message */
#define DPCClientTimeout  120.0  /* seconds; unresponsive server, client sockets */
#define DPCCommandTimeout  5.0  /* seconds; deadline to finish a request */
#define DPCHostname  "127.0.0.1"
#define DPCIOTimeout  30.0  /* seconds; stalled transfer, server sockets */
#define DPCKeyExtent  32  /* bytes; MAC and stream keys */
#define DPCMagicExtent  8
#define DPCMaxHandshakes  64  /* concurrent unauthenticated connections */
#define DPCMorphologyExtent  8
#define DPCNonceExtent  32
#define DPCHelloExtent  (DPCMagicExtent+DPCNonceExtent+DPCMorphologyExtent)
#define DPCPendingConnections  10
#define DPCPixelFrame  0x02
#define DPCPort  6668
#define DPCReplyExtent  2  /* command, status */
#define DPCRequestArguments  5
#define DPCRequestExtent  (1+8*DPCRequestArguments)
#define DPCRequestFrame  0x01
#define DPCScratchExtent  16384  /* bytes; send-side encryption buffer */
#define DPCTagExtent  32  /* bytes; HMAC-SHA256 */
#define DPCPointExtent  32  /* bytes; X25519 public value */
#define DPCSessionIdExtent  (2*DPCHelloExtent)
#define DPCTranscriptExtent  (DPCSessionIdExtent+2*DPCPointExtent)

static SemaphoreInfo
  *dpc_semaphore = (SemaphoreInfo *) NULL;

#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0
#endif
#if defined(MAGICKCORE_HAVE_WINSOCK2)
#  define DPC_EINTR  WSAEINTR
#  define DPC_INVALID_SOCKET  INVALID_SOCKET
#else
#  define DPC_EINTR  EINTR
#  define DPC_INVALID_SOCKET  (-1)
#endif

/*
  Typedef declarations.
*/
typedef struct _SHA256Hash
{
  uint32_t
    state[8];

  uint64_t
    count;

  unsigned char
    buffer[64];
} SHA256Hash;

typedef struct _HMACInfo
{
  SHA256Hash
    inner,
    outer;
} HMACInfo;

typedef struct _DPCChannel
{
  unsigned char
    mac_key[DPCKeyExtent],
    stream_key[DPCKeyExtent];

  uint64_t
    sequence;  /* frames sent or received so far, never reused */
} DPCChannel;

typedef struct _DPCSession
{
  DPCChannel
    send,
    receive;

  MagickBooleanType
    failed;  /* the stream is out of sync: refuse further use */
} DPCSession;

typedef struct _DPCClientInfo
{
  SOCKET_TYPE
    file;

  unsigned char
    auth_key[DPCKeyExtent];
} DPCClientInfo;

/*
  Static declarations.
*/
static const unsigned char
  DPCMagic[DPCMagicExtent] = { 'I', 'M', '6', 'D', 'P', 'C', 0x00, 0x03 };

static MagickBooleanType
  dpc_server_active = MagickFalse;

static MagickThreadKey
  dpc_server_key;

static size_t
  dpc_handshakes = 0;

#if defined(MAGICKCORE_HAVE_WINSOCK2)
static SemaphoreInfo
  *winsock2_semaphore = (SemaphoreInfo *) NULL;

static WSADATA
  *wsaData = (WSADATA*) NULL;
#endif

/*
  Key hygiene.
*/
static void WipeDPCKey(void *key,const size_t length)
{
  volatile unsigned char
    *p = (volatile unsigned char *) key;

  size_t
    i;

  /*
    Clear key material; volatile keeps the stores from being optimized away.
  */
  for (i=0; i < length; i++)
    p[i]=0;
}

static char *DestroyDPCSecret(char *shared_secret)
{
  if (shared_secret != (char *) NULL)
    {
      WipeDPCKey(shared_secret,strlen(shared_secret));
      shared_secret=DestroyString(shared_secret);
    }
  return((char *) NULL);
}

static char *GetDPCSharedSecret(void)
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

static inline int CompareDPCTag(const unsigned char *a,const unsigned char *b,
  const size_t length)
{
  size_t
    i;

  volatile unsigned char
    difference = 0;

  /*
    Constant-time comparison.
  */
  for (i=0; i < length; i++)
    difference|=(unsigned char) (a[i] ^ b[i]);
  return(difference == 0 ? 0 : -1);
}

static inline void EncodeDPCInteger(const uint64_t value,unsigned char *p)
{
  size_t
    i;

  /*
    Serialize little-endian so hosts of any byte order or word size agree.
  */
  for (i=0; i < 8; i++)
    p[i]=(unsigned char) (value >> (8*i));
}

static inline uint64_t DecodeDPCInteger(const unsigned char *p)
{
  size_t
    i;

  uint64_t
    value = 0;

  for (i=0; i < 8; i++)
    value|=((uint64_t) p[i]) << (8*i);
  return(value);
}

/*
  SHA-256 (FIPS 180-4).
*/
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
  const unsigned char *data)
{
#define ROTRIGHT(a,b)  (((a) >> (b)) | ((a) << (32-(b))))
#define EP0(x)  (ROTRIGHT(x,2) ^ ROTRIGHT(x,13) ^ ROTRIGHT(x,22))
#define EP1(x)  (ROTRIGHT(x,6) ^ ROTRIGHT(x,11) ^ ROTRIGHT(x,25))
#define CH(x,y,z)  (((x) & (y)) ^ (~(x) & (z)))
#define MAJ(x,y,z)  (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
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
  size_t length)
{
  size_t
    index = (size_t) ((sha256_hash->count/8) % 64);

  if (length == 0)
    return;
  sha256_hash->count+=(uint64_t) length*8;
  if (index != 0)
    {
      size_t
        extent = 64-index;

      if (length < extent)
        {
          (void) memcpy(sha256_hash->buffer+index,data,length);
          return;
        }
      (void) memcpy(sha256_hash->buffer+index,data,extent);
      TransformSHA256Hash(sha256_hash,sha256_hash->buffer);
      data+=extent;
      length-=extent;
    }
  for ( ; length >= 64; length-=64)
  {
    TransformSHA256Hash(sha256_hash,data);
    data+=64;
  }
  if (length != 0)
    (void) memcpy(sha256_hash->buffer,data,length);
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
  (void) memset(pad+1,0,sizeof(pad)-1);
  UpdateSHA256Hash(sha256_hash,pad,pad_length);
  for (i=0; i < 8; i++)
    pad[i]=(unsigned char) (bit_count >> ((7-i)*8));
  UpdateSHA256Hash(sha256_hash,pad,8);
  for (i=0; i < 32; i++)
    hash[i]=(unsigned char) (sha256_hash->state[i/4] >> ((3-(i % 4))*8));
}

/*
  HMAC-SHA256 (RFC 2104).
*/
static void InitializeHMAC(HMACInfo *hmac_info,const unsigned char *key,
  const size_t length)
{
  size_t
    i;

  unsigned char
    block[64],
    pad[64];

  (void) memset(block,0,sizeof(block));
  if (length > sizeof(block))
    {
      InitializeSHA256Hash(&hmac_info->inner);
      UpdateSHA256Hash(&hmac_info->inner,key,length);
      FinalizeSHA256Hash(&hmac_info->inner,block);
    }
  else
    if (length != 0)
      (void) memcpy(block,key,length);
  for (i=0; i < sizeof(block); i++)
    pad[i]=block[i] ^ 0x36;
  InitializeSHA256Hash(&hmac_info->inner);
  UpdateSHA256Hash(&hmac_info->inner,pad,sizeof(pad));
  for (i=0; i < sizeof(block); i++)
    pad[i]=block[i] ^ 0x5c;
  InitializeSHA256Hash(&hmac_info->outer);
  UpdateSHA256Hash(&hmac_info->outer,pad,sizeof(pad));
  WipeDPCKey(block,sizeof(block));
  WipeDPCKey(pad,sizeof(pad));
}

static inline void UpdateHMAC(HMACInfo *hmac_info,const unsigned char *data,
  const size_t length)
{
  UpdateSHA256Hash(&hmac_info->inner,data,length);
}

static void FinalizeHMAC(HMACInfo *hmac_info,unsigned char mac[DPCTagExtent])
{
  unsigned char
    digest[32];

  /*
    Finish the MAC and wipe the keyed state.
  */
  FinalizeSHA256Hash(&hmac_info->inner,digest);
  UpdateSHA256Hash(&hmac_info->outer,digest,sizeof(digest));
  FinalizeSHA256Hash(&hmac_info->outer,mac);
  WipeDPCKey(digest,sizeof(digest));
  WipeDPCKey(hmac_info,sizeof(*hmac_info));
}

static void ComputeDPCMac(const unsigned char *key,const char *label,
  const unsigned char *message,const size_t length,
  unsigned char mac[DPCTagExtent])
{
  HMACInfo
    hmac_info;

  /*
    HMAC(key,label || 0 || message): the label separates each use of the key.
  */
  InitializeHMAC(&hmac_info,key,DPCKeyExtent);
  UpdateHMAC(&hmac_info,(const unsigned char *) label,strlen(label)+1);
  UpdateHMAC(&hmac_info,message,length);
  FinalizeHMAC(&hmac_info,mac);
}

static MagickBooleanType AcquireDPCAuthenticationKey(
  unsigned char auth_key[DPCKeyExtent])
{
  static const unsigned char
    salt[DPCKeyExtent] = "ImageMagick-6 DPC v3 secret";

  char
    *shared_secret;

  /*
    Reduce the shared secret to a fixed-size key.  It only ever selects the
    key-exchange generator, so it is never exposed to offline guessing.
  */
  shared_secret=GetDPCSharedSecret();
  if (shared_secret == (char *) NULL)
    return(MagickFalse);
  ComputeDPCMac(salt,"secret",(const unsigned char *) shared_secret,
    strlen(shared_secret),auth_key);
  shared_secret=DestroyDPCSecret(shared_secret);
  return(MagickTrue);
}

/*
  Curve25519 (RFC 7748) with field elements as sixteen 16-bit limbs, after
  TweetNaCl (public domain).  Everything here runs in constant time.
*/
typedef int64_t
  FieldElement[16];

static const FieldElement
  Curve25519A = { 0x6d06, 0x0007 },  /* 486662 */
  Curve25519A24 = { 0xdb41, 0x0001 };  /* 121665 */

static void CarryFieldElement(FieldElement o)
{
  int64_t
    c;

  ssize_t
    i;

  for (i=0; i < 16; i++)
  {
    o[i]+=65536;
    c=o[i] >> 16;
    o[(i+1)*(i < 15)]+=c-1+37*(c-1)*(i == 15);
    o[i]-=c*65536;
  }
}

static void SwapFieldElements(FieldElement p,FieldElement q,const int64_t bit)
{
  int64_t
    c = ~(bit-1),
    t;

  ssize_t
    i;

  /*
    Swap p and q when bit is 1.
  */
  for (i=0; i < 16; i++)
  {
    t=c & (p[i] ^ q[i]);
    p[i]^=t;
    q[i]^=t;
  }
}

static void PackFieldElement(unsigned char *o,const FieldElement n)
{
  FieldElement
    m,
    t;

  int64_t
    b;

  ssize_t
    i,
    j;

  /*
    Serialize the unique representative in [0,p).
  */
  for (i=0; i < 16; i++)
    t[i]=n[i];
  CarryFieldElement(t);
  CarryFieldElement(t);
  CarryFieldElement(t);
  for (j=0; j < 2; j++)
  {
    m[0]=t[0]-0xffed;
    for (i=1; i < 15; i++)
    {
      m[i]=t[i]-0xffff-((m[i-1] >> 16) & 1);
      m[i-1]&=0xffff;
    }
    m[15]=t[15]-0x7fff-((m[14] >> 16) & 1);
    b=(m[15] >> 16) & 1;
    m[14]&=0xffff;
    SwapFieldElements(t,m,1-b);
  }
  for (i=0; i < 16; i++)
  {
    o[2*i]=(unsigned char) (t[i] & 0xff);
    o[2*i+1]=(unsigned char) (t[i] >> 8);
  }
  WipeDPCKey(m,sizeof(m));
  WipeDPCKey(t,sizeof(t));
}

static void UnpackFieldElement(FieldElement o,const unsigned char *n)
{
  ssize_t
    i;

  for (i=0; i < 16; i++)
    o[i]=(int64_t) n[2*i]+((int64_t) n[2*i+1] << 8);
  o[15]&=0x7fff;
}

static void AddFieldElements(FieldElement o,const FieldElement a,
  const FieldElement b)
{
  ssize_t
    i;

  for (i=0; i < 16; i++)
    o[i]=a[i]+b[i];
}

static void SubtractFieldElements(FieldElement o,const FieldElement a,
  const FieldElement b)
{
  ssize_t
    i;

  for (i=0; i < 16; i++)
    o[i]=a[i]-b[i];
}

static void MultiplyFieldElements(FieldElement o,const FieldElement a,
  const FieldElement b)
{
  int64_t
    t[31];

  ssize_t
    i,
    j;

  for (i=0; i < 31; i++)
    t[i]=0;
  for (i=0; i < 16; i++)
    for (j=0; j < 16; j++)
      t[i+j]+=a[i]*b[j];
  for (i=0; i < 15; i++)
    t[i]+=38*t[i+16];
  for (i=0; i < 16; i++)
    o[i]=t[i];
  CarryFieldElement(o);
  CarryFieldElement(o);
  WipeDPCKey(t,sizeof(t));
}

static void PowerFieldElement(FieldElement o,const FieldElement n,
  const MagickBooleanType invert)
{
  FieldElement
    c;

  ssize_t
    i;

  /*
    Raise n to p-2 (its inverse; zero maps to zero) or to (p-5)/8.
  */
  for (i=0; i < 16; i++)
    c[i]=n[i];
  if (invert != MagickFalse)
    for (i=253; i >= 0; i--)
    {
      MultiplyFieldElements(c,c,c);
      if ((i != 2) && (i != 4))
        MultiplyFieldElements(c,c,n);
    }
  else
    for (i=250; i >= 0; i--)
    {
      MultiplyFieldElements(c,c,c);
      if (i != 1)
        MultiplyFieldElements(c,c,n);
    }
  for (i=0; i < 16; i++)
    o[i]=c[i];
  WipeDPCKey(c,sizeof(c));
}

static void X25519(unsigned char q[DPCPointExtent],
  const unsigned char n[DPCPointExtent],const unsigned char p[DPCPointExtent])
{
  FieldElement
    a,
    b,
    c,
    d,
    e,
    f,
    x;

  int64_t
    r;

  ssize_t
    i;

  unsigned char
    z[32];

  /*
    Montgomery ladder: q = clamp(n)*p.
  */
  (void) memcpy(z,n,sizeof(z));
  z[31]=(unsigned char) ((n[31] & 127) | 64);
  z[0]&=248;
  UnpackFieldElement(x,p);
  for (i=0; i < 16; i++)
  {
    b[i]=x[i];
    d[i]=a[i]=c[i]=0;
  }
  a[0]=d[0]=1;
  for (i=254; i >= 0; i--)
  {
    r=(z[i >> 3] >> (i & 7)) & 1;
    SwapFieldElements(a,b,r);
    SwapFieldElements(c,d,r);
    AddFieldElements(e,a,c);
    SubtractFieldElements(a,a,c);
    AddFieldElements(c,b,d);
    SubtractFieldElements(b,b,d);
    MultiplyFieldElements(d,e,e);
    MultiplyFieldElements(f,a,a);
    MultiplyFieldElements(a,c,a);
    MultiplyFieldElements(c,b,e);
    AddFieldElements(e,a,c);
    SubtractFieldElements(a,a,c);
    MultiplyFieldElements(b,a,a);
    SubtractFieldElements(c,d,f);
    MultiplyFieldElements(a,c,Curve25519A24);
    AddFieldElements(a,a,d);
    MultiplyFieldElements(c,c,a);
    MultiplyFieldElements(a,d,f);
    MultiplyFieldElements(d,b,x);
    MultiplyFieldElements(b,e,e);
    SwapFieldElements(a,b,r);
    SwapFieldElements(c,d,r);
  }
  PowerFieldElement(c,c,MagickTrue);
  MultiplyFieldElements(a,a,c);
  PackFieldElement(q,a);
  WipeDPCKey(a,sizeof(a));
  WipeDPCKey(b,sizeof(b));
  WipeDPCKey(c,sizeof(c));
  WipeDPCKey(d,sizeof(d));
  WipeDPCKey(e,sizeof(e));
  WipeDPCKey(f,sizeof(f));
  WipeDPCKey(z,sizeof(z));
}

static void GetDPCGenerator(const unsigned char *auth_key,
  const unsigned char *session_id,unsigned char generator[DPCPointExtent])
{
  FieldElement
    gx,
    one = { 1 },
    r,
    t,
    x1,
    x2,
    zero = { 0 };

  int64_t
    square;

  size_t
    i;

  unsigned char
    difference = 0,
    hash[DPCKeyExtent],
    is_one = 0,
    is_zero = 0;

  /*
    Hash the secret and the session id to a point on Curve25519 with the
    Elligator 2 map (RFC 9380, section 6.7.1).  Nobody knows the discrete log
    between the generators of two different secrets, which is what stops a
    recorded or solicited handshake from confirming more than one guess.
  */
  ComputeDPCMac(auth_key,"generator",session_id,DPCSessionIdExtent,hash);
  UnpackFieldElement(r,hash);
  MultiplyFieldElements(t,r,r);
  AddFieldElements(t,t,t);
  AddFieldElements(t,t,one);  /* 1+2r^2, never zero: -1/2 is not a square */
  PowerFieldElement(t,t,MagickTrue);
  MultiplyFieldElements(x1,Curve25519A,t);
  SubtractFieldElements(x1,zero,x1);  /* x1 = -A/(1+2r^2) */
  SubtractFieldElements(x2,zero,x1);
  SubtractFieldElements(x2,x2,Curve25519A);  /* x2 = -x1-A */
  AddFieldElements(gx,x1,Curve25519A);
  MultiplyFieldElements(gx,gx,x1);
  AddFieldElements(gx,gx,one);
  MultiplyFieldElements(gx,gx,x1);  /* gx = x1^3+A*x1^2+x1 */
  /*
    Euler's criterion: gx^((p-1)/2) = (gx^((p-5)/8))^4 * gx^2 is 1 when gx is
    a nonzero square.  Choose x1 if gx is a square, x2 otherwise.
  */
  PowerFieldElement(t,gx,MagickFalse);
  MultiplyFieldElements(t,t,t);
  MultiplyFieldElements(t,t,t);
  MultiplyFieldElements(r,gx,gx);
  MultiplyFieldElements(t,t,r);
  PackFieldElement(hash,t);
  for (i=1; i < sizeof(hash); i++)
    difference|=hash[i];
  is_one=(unsigned char) (difference | (hash[0] ^ 1));
  is_zero=(unsigned char) (difference | hash[0]);
  square=(int64_t) (((((uint32_t) is_one)-1) >> 31) |
    ((((uint32_t) is_zero)-1) >> 31));
  SwapFieldElements(x1,x2,1-square);
  PackFieldElement(generator,x1);
  WipeDPCKey(hash,sizeof(hash));
  WipeDPCKey(gx,sizeof(gx));
  WipeDPCKey(r,sizeof(r));
  WipeDPCKey(t,sizeof(t));
  WipeDPCKey(x1,sizeof(x1));
  WipeDPCKey(x2,sizeof(x2));
}

static void DPCKeystream(const DPCChannel *channel,const MagickSizeType offset,
  unsigned char *data,const size_t length)
{
  SHA256Hash
    block_hash,
    keyed_hash;

  size_t
    i = 0,
    j = (size_t) (offset & 31),
    k;

  uint64_t
    block = (uint64_t) (offset >> 5);

  unsigned char
    counter[8],
    keystream[32];

  /*
    XOR data with keystream block n = SHA-256(stream key || sequence || n).
    The sequence number is unique per frame and the key per connection and
    direction, so no keystream is ever reused.
  */
  InitializeSHA256Hash(&keyed_hash);
  UpdateSHA256Hash(&keyed_hash,channel->stream_key,DPCKeyExtent);
  EncodeDPCInteger(channel->sequence,counter);
  UpdateSHA256Hash(&keyed_hash,counter,sizeof(counter));
  while (i < length)
  {
    block_hash=keyed_hash;
    EncodeDPCInteger(block++,counter);
    UpdateSHA256Hash(&block_hash,counter,sizeof(counter));
    FinalizeSHA256Hash(&block_hash,keystream);
    for (k=j; (k < sizeof(keystream)) && (i < length); k++)
      data[i++]^=keystream[k];
    j=0;
  }
  WipeDPCKey(keystream,sizeof(keystream));
  WipeDPCKey(&block_hash,sizeof(block_hash));
  WipeDPCKey(&keyed_hash,sizeof(keyed_hash));
}

/*
  Socket methods.
*/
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
    Disable Nagle, and probe idle peers so a host that vanishes without
    closing its connection cannot pin a cache forever.
  */
  (void) setsockopt(file,IPPROTO_TCP,TCP_NODELAY,(const char *) &one,
    (socklen_t) sizeof(one));
  (void) setsockopt(file,SOL_SOCKET,SO_KEEPALIVE,(const char *) &one,
    (socklen_t) sizeof(one));
#if defined(TCP_KEEPIDLE) && defined(TCP_KEEPINTVL) && defined(TCP_KEEPCNT)
  {
    int
      count = 6,
      idle = 60,
      interval = 10;

    (void) setsockopt(file,IPPROTO_TCP,TCP_KEEPIDLE,(const char *) &idle,
      (socklen_t) sizeof(idle));
    (void) setsockopt(file,IPPROTO_TCP,TCP_KEEPINTVL,(const char *) &interval,
      (socklen_t) sizeof(interval));
    (void) setsockopt(file,IPPROTO_TCP,TCP_KEEPCNT,(const char *) &count,
      (socklen_t) sizeof(count));
  }
#endif
#if defined(SO_NOSIGPIPE)
  /*
    macOS and the BSDs lack MSG_NOSIGNAL: suppress SIGPIPE on the socket so a
    peer that disconnects cannot terminate the process.
  */
  (void) setsockopt(file,SOL_SOCKET,SO_NOSIGPIPE,(const char *) &one,
    (socklen_t) sizeof(one));
#endif
}

static int SetSocketTimeout(SOCKET_TYPE file,const int option,double seconds)
{
  /*
    Set a send or receive timeout; zero (or less) means block indefinitely.
  */
  if (seconds < 0.0)
    seconds=0.0;
#if defined(MAGICKCORE_HAVE_WINSOCK2)
  {
    DWORD
      timeout = (DWORD) (seconds*1000.0);

    if ((seconds > 0.0) && (timeout == 0))
      timeout=1;  /* zero would mean "no timeout" */
    return(setsockopt(file,SOL_SOCKET,option,(const char *) &timeout,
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
    return(setsockopt(file,SOL_SOCKET,option,(const char *) &tv,
      (socklen_t) sizeof(tv)));
  }
#endif
}

static MagickOffsetType dpc_receive(SOCKET_TYPE file,
  const MagickSizeType length,unsigned char *magick_restrict message)
{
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
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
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
    if (GetSocketError() == DPC_EINTR)
      continue;
    return(-1);
  }
  return(offset);
}

static MagickOffsetType dpc_receive_deadline(SOCKET_TYPE file,
  const MagickSizeType length,unsigned char *magick_restrict message,
  const double timeout,const double restore)
{
  double
    deadline = (double) time((time_t *) NULL)+timeout;

  MagickOffsetType
    offset = 0,
    status = (-1);

  size_t
    chunk;

  ssize_t
    count;

  /*
    Receive exactly length bytes before an absolute deadline, so a peer that
    trickles one byte at a time cannot stretch a small message indefinitely.
    Then restore the caller's receive timeout.
  */
  while (offset < (MagickOffsetType) length)
  {
    double
      remaining = deadline-(double) time((time_t *) NULL);

    if (remaining <= 0.0)
      break;
    (void) SetSocketTimeout(file,SO_RCVTIMEO,remaining);
    chunk=(size_t) (length-(MagickSizeType) offset);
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
    if (GetSocketError() == DPC_EINTR)
      continue;
    break;  /* timeout expired == deadline reached */
  }
  if (offset >= (MagickOffsetType) length)
    status=offset;
  (void) SetSocketTimeout(file,SO_RCVTIMEO,restore);
  return(status);
}

static MagickOffsetType dpc_send(SOCKET_TYPE file,const MagickSizeType length,
  const void *magick_restrict message)
{
  MagickOffsetType
    i;

  ssize_t
    count;

  /*
    Ensure a complete message is sent; errno is not set by Winsock, so ask
    the platform for the socket error.
  */
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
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
      wsaData=(WSADATA *) AcquireCriticalMemory(sizeof(WSADATA));
      if (WSAStartup(MAKEWORD(2,2),wsaData) != 0)
        ThrowFatalException(CacheFatalError,"WSAStartup failed");
    }
  if (use_lock != MagickFalse)
    UnlockSemaphoreInfo(winsock2_semaphore);
}
#endif

/*
  Authenticated frames.
*/
static void InitializeDPCTag(HMACInfo *hmac_info,const DPCChannel *channel,
  const unsigned char type,const MagickSizeType length)
{
  unsigned char
    header[17];

  /*
    Every tag covers the frame's position in the stream, its type, and its
    length, so a frame cannot be replayed, reordered, truncated, or mistaken
    for a frame of another kind.
  */
  InitializeHMAC(hmac_info,channel->mac_key,DPCKeyExtent);
  EncodeDPCInteger(channel->sequence,header);
  header[8]=type;
  EncodeDPCInteger((uint64_t) length,header+9);
  UpdateHMAC(hmac_info,header,sizeof(header));
}

static MagickBooleanType SendDPCMessage(SOCKET_TYPE file,DPCChannel *channel,
  const unsigned char *message,const size_t extent)
{
  HMACInfo
    hmac_info;

  MagickOffsetType
    count;

  unsigned char
    frame[DPCRequestExtent+DPCTagExtent];

  /*
    Send a request or a reply followed by its tag.
  */
  if (extent > DPCRequestExtent)
    return(MagickFalse);
  (void) memcpy(frame,message,extent);
  InitializeDPCTag(&hmac_info,channel,DPCRequestFrame,(MagickSizeType) extent);
  UpdateHMAC(&hmac_info,message,extent);
  FinalizeHMAC(&hmac_info,frame+extent);
  channel->sequence++;
  count=dpc_send(file,(MagickSizeType) (extent+DPCTagExtent),frame);
  return(count == (MagickOffsetType) (extent+DPCTagExtent) ? MagickTrue :
    MagickFalse);
}

static MagickBooleanType VerifyDPCMessage(DPCChannel *channel,
  const unsigned char *frame,const size_t extent)
{
  HMACInfo
    hmac_info;

  unsigned char
    tag[DPCTagExtent];

  /*
    Verify the tag that follows a received request or reply.
  */
  InitializeDPCTag(&hmac_info,channel,DPCRequestFrame,(MagickSizeType) extent);
  UpdateHMAC(&hmac_info,frame,extent);
  FinalizeHMAC(&hmac_info,tag);
  if (CompareDPCTag(tag,frame+extent,sizeof(tag)) != 0)
    return(MagickFalse);
  channel->sequence++;
  return(MagickTrue);
}

static MagickOffsetType SendDPCPixels(SOCKET_TYPE file,DPCChannel *channel,
  const unsigned char *request,const MagickSizeType length,
  const unsigned char *pixels)
{
  HMACInfo
    hmac_info;

  MagickOffsetType
    count;

  MagickSizeType
    offset;

  unsigned char
    scratch[DPCScratchExtent],
    tag[DPCTagExtent];

  /*
    Encrypt the pixels, then authenticate the ciphertext together with the
    request it belongs to.
  */
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  InitializeDPCTag(&hmac_info,channel,DPCPixelFrame,length);
  UpdateHMAC(&hmac_info,request,DPCRequestExtent);
  for (offset=0; offset < length; )
  {
    size_t
      chunk = (size_t) MagickMin(length-offset,(MagickSizeType)
        sizeof(scratch));

    (void) memcpy(scratch,pixels+offset,chunk);
    DPCKeystream(channel,offset,scratch,chunk);
    UpdateHMAC(&hmac_info,scratch,chunk);
    count=dpc_send(file,(MagickSizeType) chunk,scratch);
    if (count != (MagickOffsetType) chunk)
      break;
    offset+=(MagickSizeType) chunk;
  }
  FinalizeHMAC(&hmac_info,tag);
  WipeDPCKey(scratch,sizeof(scratch));
  channel->sequence++;
  if (offset != length)
    return(-1);
  count=dpc_send(file,sizeof(tag),tag);
  if (count != (MagickOffsetType) sizeof(tag))
    return(-1);
  return((MagickOffsetType) length);
}

static MagickOffsetType ReceiveDPCPixels(SOCKET_TYPE file,DPCChannel *channel,
  const unsigned char *request,const MagickSizeType length,
  unsigned char *pixels)
{
  HMACInfo
    hmac_info;

  MagickOffsetType
    count;

  unsigned char
    expected_tag[DPCTagExtent],
    tag[DPCTagExtent];

  /*
    Receive the ciphertext, verify its tag, and only then decrypt it.  Never
    leave unauthenticated bytes in the caller's buffer.
  */
  if (length > (MagickSizeType) MAGICK_SSIZE_MAX)
    return(-1);
  count=dpc_receive(file,length,pixels);
  if (count == (MagickOffsetType) length)
    count=dpc_receive(file,sizeof(tag),tag);
  else
    count=(-1);
  if (count != (MagickOffsetType) sizeof(tag))
    {
      (void) memset(pixels,0,(size_t) length);
      return(-1);
    }
  InitializeDPCTag(&hmac_info,channel,DPCPixelFrame,length);
  UpdateHMAC(&hmac_info,request,DPCRequestExtent);
  UpdateHMAC(&hmac_info,pixels,(size_t) length);
  FinalizeHMAC(&hmac_info,expected_tag);
  if (CompareDPCTag(tag,expected_tag,sizeof(tag)) != 0)
    {
      (void) memset(pixels,0,(size_t) length);
      return(-1);
    }
  DPCKeystream(channel,0,pixels,(size_t) length);
  channel->sequence++;
  return((MagickOffsetType) length);
}

/*
  Handshake.
*/
static void GetDPCMorphology(unsigned char morphology[DPCMorphologyExtent])
{
  const uint16_t
    byte_order = 1;

  /*
    Pixels travel in the host's native layout: both ends must agree on it or
    they would silently misinterpret each other's pixels.
  */
  (void) memset(morphology,0,DPCMorphologyExtent);
  morphology[0]=(unsigned char) MAGICKCORE_QUANTUM_DEPTH;
#if defined(MAGICKCORE_HDRI_SUPPORT)
  morphology[1]=1;
#endif
  morphology[2]=(unsigned char) sizeof(Quantum);
  morphology[3]=(unsigned char) sizeof(PixelPacket);
  morphology[4]=(unsigned char) sizeof(IndexPacket);
  morphology[5]=(*(const unsigned char *) &byte_order) == 1 ? 1 : 2;
}

static MagickBooleanType GetDPCNonce(unsigned char nonce[DPCNonceExtent])
{
  RandomInfo
    *random_info;

  StringInfo
    *entropy;

  random_info=AcquireRandomInfo();
  entropy=GetRandomKey(random_info,DPCNonceExtent);
  random_info=DestroyRandomInfo(random_info);
  if (entropy == (StringInfo *) NULL)
    return(MagickFalse);
  if (GetStringInfoLength(entropy) != DPCNonceExtent)
    {
      entropy=DestroyStringInfo(entropy);
      return(MagickFalse);
    }
  (void) memcpy(nonce,GetStringInfoDatum(entropy),DPCNonceExtent);
  entropy=DestroyStringInfo(entropy);
  return(MagickTrue);
}

static void DeriveDPCSession(const unsigned char *master_key,
  const unsigned char *transcript,const MagickBooleanType server,
  DPCSession *session)
{
  DPCChannel
    *client_channel = server != MagickFalse ? &session->receive :
      &session->send,
    *server_channel = server != MagickFalse ? &session->send :
      &session->receive;

  /*
    Each direction gets its own keys, so a frame cannot be reflected back to
    its sender.
  */
  (void) memset(session,0,sizeof(*session));
  ComputeDPCMac(master_key,"client mac key",transcript,DPCTranscriptExtent,
    client_channel->mac_key);
  ComputeDPCMac(master_key,"client stream key",transcript,DPCTranscriptExtent,
    client_channel->stream_key);
  ComputeDPCMac(master_key,"server mac key",transcript,DPCTranscriptExtent,
    server_channel->mac_key);
  ComputeDPCMac(master_key,"server stream key",transcript,DPCTranscriptExtent,
    server_channel->stream_key);
}

static MagickBooleanType GetDPCKeyShare(const unsigned char *auth_key,
  const unsigned char *session_id,unsigned char scalar[DPCPointExtent],
  unsigned char share[DPCPointExtent])
{
  unsigned char
    generator[DPCPointExtent];

  /*
    Pick a fresh secret scalar y and compute our key share Y = y*G.
  */
  if (GetDPCNonce(scalar) == MagickFalse)
    return(MagickFalse);
  GetDPCGenerator(auth_key,session_id,generator);
  X25519(share,scalar,generator);
  WipeDPCKey(generator,sizeof(generator));
  return(MagickTrue);
}

static MagickBooleanType GetDPCMasterKey(const unsigned char *scalar,
  const unsigned char *share,const unsigned char *transcript,
  unsigned char master_key[DPCKeyExtent])
{
  size_t
    i;

  unsigned char
    difference = 0,
    shared_key[DPCPointExtent];

  /*
    K = y*Y'.  A peer that sends a low-order point forces K to zero whatever
    the secret is: refuse it.
  */
  X25519(shared_key,scalar,share);
  for (i=0; i < sizeof(shared_key); i++)
    difference|=shared_key[i];
  ComputeDPCMac(shared_key,"master key",transcript,DPCTranscriptExtent,
    master_key);
  WipeDPCKey(shared_key,sizeof(shared_key));
  return(difference != 0 ? MagickTrue : MagickFalse);
}

static const char *DPCClientHandshake(SOCKET_TYPE file,
  const unsigned char *auth_key,DPCSession *session)
{
  const char
    *reason = (const char *) NULL;

  MagickOffsetType
    count;

  unsigned char
    master_key[DPCKeyExtent],
    message[DPCPointExtent+DPCTagExtent],
    morphology[DPCMorphologyExtent],
    proof[DPCTagExtent],
    scalar[DPCPointExtent],
    transcript[DPCTranscriptExtent],
    *hello = transcript+DPCHelloExtent,
    *client_share = transcript+DPCSessionIdExtent,
    *server_share = transcript+DPCSessionIdExtent+DPCPointExtent;

  /*
    Authenticate the server and derive the session keys; returns NULL on
    success, otherwise the reason for the failure.
  */
  count=dpc_receive_deadline(file,DPCHelloExtent,transcript,DPCAuthTimeout,
    DPCAuthTimeout);
  if (count != (MagickOffsetType) DPCHelloExtent)
    return("no response from server");
  if (memcmp(transcript,DPCMagic,DPCMagicExtent) != 0)
    return("incompatible protocol version");
  GetDPCMorphology(morphology);
  if (memcmp(transcript+DPCMagicExtent+DPCNonceExtent,morphology,
       DPCMorphologyExtent) != 0)
    return("incompatible quantum depth, HDRI setting, or byte order");
  (void) memcpy(hello,DPCMagic,DPCMagicExtent);
  if (GetDPCNonce(hello+DPCMagicExtent) == MagickFalse)
    return("unable to generate nonce");
  (void) memcpy(hello+DPCMagicExtent+DPCNonceExtent,morphology,
    DPCMorphologyExtent);
  if (GetDPCKeyShare(auth_key,transcript,scalar,client_share) == MagickFalse)
    return("unable to generate nonce");
  count=dpc_send(file,DPCHelloExtent+DPCPointExtent,hello);
  if (count == (MagickOffsetType) (DPCHelloExtent+DPCPointExtent))
    count=dpc_receive_deadline(file,sizeof(message),message,DPCAuthTimeout,
      DPCClientTimeout);
  else
    count=(-1);
  if (count != (MagickOffsetType) sizeof(message))
    {
      WipeDPCKey(scalar,sizeof(scalar));
      return("authentication failed");
    }
  (void) memcpy(server_share,message,DPCPointExtent);
  if (GetDPCMasterKey(scalar,server_share,transcript,master_key) ==
      MagickFalse)
    reason="authentication failed";
  WipeDPCKey(scalar,sizeof(scalar));
  ComputeDPCMac(master_key,"server proof",transcript,DPCTranscriptExtent,
    proof);
  if (CompareDPCTag(proof,message+DPCPointExtent,sizeof(proof)) != 0)
    reason="authentication failed";
  if (reason == (const char *) NULL)
    {
      /*
        The server knows the secret; prove that we do too.
      */
      ComputeDPCMac(master_key,"client proof",transcript,DPCTranscriptExtent,
        proof);
      count=dpc_send(file,sizeof(proof),proof);
      if (count != (MagickOffsetType) sizeof(proof))
        reason="unable to send credentials";
      else
        DeriveDPCSession(master_key,transcript,MagickFalse,session);
    }
  WipeDPCKey(master_key,sizeof(master_key));
  WipeDPCKey(proof,sizeof(proof));
  return(reason);
}

static MagickBooleanType DPCServerHandshake(SOCKET_TYPE file,
  const unsigned char *auth_key,DPCSession *session)
{
  MagickBooleanType
    status;

  MagickOffsetType
    count;

  unsigned char
    master_key[DPCKeyExtent],
    message[DPCPointExtent+DPCTagExtent],
    proof[DPCTagExtent],
    scalar[DPCPointExtent],
    transcript[DPCTranscriptExtent],
    *hello = transcript+DPCHelloExtent,
    *server_share = transcript+DPCSessionIdExtent+DPCPointExtent;

  /*
    Exchange hellos; the peer must speak this protocol and pixel layout.
  */
  (void) memcpy(transcript,DPCMagic,DPCMagicExtent);
  if (GetDPCNonce(transcript+DPCMagicExtent) == MagickFalse)
    return(MagickFalse);
  GetDPCMorphology(transcript+DPCMagicExtent+DPCNonceExtent);
  count=dpc_send(file,DPCHelloExtent,transcript);
  if (count != (MagickOffsetType) DPCHelloExtent)
    return(MagickFalse);
  count=dpc_receive_deadline(file,DPCHelloExtent+DPCPointExtent,hello,
    DPCAuthTimeout,DPCIOTimeout);
  if (count != (MagickOffsetType) (DPCHelloExtent+DPCPointExtent))
    return(MagickFalse);
  if ((memcmp(hello,DPCMagic,DPCMagicExtent) != 0) ||
      (memcmp(hello+DPCMagicExtent+DPCNonceExtent,transcript+DPCMagicExtent+
        DPCNonceExtent,DPCMorphologyExtent) != 0))
    return(MagickFalse);
  /*
    Send our key share and proof.  The proof is keyed by K = y*Ya, which the
    client can only reproduce for the one secret its Ya was built from.
  */
  if (GetDPCKeyShare(auth_key,transcript,scalar,server_share) == MagickFalse)
    return(MagickFalse);
  status=GetDPCMasterKey(scalar,transcript+DPCSessionIdExtent,transcript,
    master_key);
  WipeDPCKey(scalar,sizeof(scalar));
  if (status != MagickFalse)
    {
      (void) memcpy(message,server_share,DPCPointExtent);
      ComputeDPCMac(master_key,"server proof",transcript,DPCTranscriptExtent,
        message+DPCPointExtent);
      count=dpc_send(file,sizeof(message),message);
      if (count == (MagickOffsetType) sizeof(message))
        count=dpc_receive_deadline(file,sizeof(message)-DPCPointExtent,message,
          DPCAuthTimeout,DPCIOTimeout);
      else
        count=(-1);
      ComputeDPCMac(master_key,"client proof",transcript,DPCTranscriptExtent,
        proof);
      if ((count != (MagickOffsetType) sizeof(proof)) ||
          (CompareDPCTag(proof,message,sizeof(proof)) != 0))
        status=MagickFalse;
    }
  if (status != MagickFalse)
    DeriveDPCSession(master_key,transcript,MagickTrue,session);
  WipeDPCKey(master_key,sizeof(master_key));
  WipeDPCKey(proof,sizeof(proof));
  return(status);
}
#endif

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
%  AcquireDistributeCacheInfo() allocates the DistributeCacheInfo structure
%  and connects to a distributed pixel cache server.  It returns NULL if no
%  server can be reached and authenticated.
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

#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static int ConnectPixelCacheServer(const char *hostname,const int port,
  ExceptionInfo *exception)
{
  char
    *message,
    service[MagickPathExtent];

  int
    error,
    status;

  SOCKET_TYPE
    client_socket;

  struct addrinfo
    hints,
    *p,
    *result;

  /*
    Connect to the distributed pixel cache server.
  */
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
        error=GetSocketError();
        continue;
      }
    if (connect(client_socket,p->ai_addr,(socklen_t) p->ai_addrlen) == 0)
      break;
    error=GetSocketError();
    CLOSE_SOCKET(client_socket);
    client_socket=DPC_INVALID_SOCKET;
  }
  freeaddrinfo(result);
  if (client_socket == DPC_INVALID_SOCKET)
    {
      message=GetExceptionMessage(error);
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': %s",hostname,message);
      message=DestroyString(message);
      return(-1);
    }
  ConfigureDPCSocket(client_socket);
  /*
    Never wait forever on a server that stops responding.
  */
  (void) SetSocketTimeout(client_socket,SO_RCVTIMEO,DPCClientTimeout);
  (void) SetSocketTimeout(client_socket,SO_SNDTIMEO,DPCClientTimeout);
  return((int) client_socket);
}

static MagickBooleanType IsDPCServerThread(void)
{
  MagickBooleanType
    active;

  /*
    Is this thread serving a distributed pixel cache client?
  */
  if (dpc_semaphore == (SemaphoreInfo *) NULL)
    ActivateSemaphoreInfo(&dpc_semaphore);
  LockSemaphoreInfo(dpc_semaphore);
  active=dpc_server_active;
  UnlockSemaphoreInfo(dpc_semaphore);
  if (active == MagickFalse)
    return(MagickFalse);
  return(GetMagickThreadValue(dpc_server_key) != (void *) NULL ? MagickTrue :
    MagickFalse);
}
#endif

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
    argc = 0;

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
  argc=0;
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

  /*
    Connect to the distributed pixel cache server.
  */
  server_info=(DistributeCacheInfo *) AcquireCriticalMemory(
    sizeof(*server_info));
  (void) memset(server_info,0,sizeof(*server_info));
  server_info->signature=MagickCoreSignature;
  server_info->file=(-1);
  hostname=GetHostname(&server_info->port,exception);
  (void) CopyMagickString(server_info->hostname,hostname,MagickPathExtent);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  {
    const char
      *reason = (const char *) NULL;

    DPCSession
      *session;

    unsigned char
      auth_key[DPCKeyExtent];

    if (IsDPCServerThread() != MagickFalse)
      reason="a pixel cache server cannot distribute its own pixel cache";
    else
      if (AcquireDPCAuthenticationKey(auth_key) == MagickFalse)
        reason="shared secret required";
    if (reason != (const char *) NULL)
      (void) ThrowMagickException(exception,GetMagickModule(),CacheError,
        "DistributedPixelCache","'%s': %s",hostname,reason);
    else
      {
        server_info->file=ConnectPixelCacheServer(hostname,server_info->port,
          exception);
        if (server_info->file != -1)
          {
            session=(DPCSession *) AcquireMagickMemory(sizeof(*session));
            if (session == (DPCSession *) NULL)
              reason="memory allocation failed";
            else
              {
                (void) memset(session,0,sizeof(*session));
                server_info->session=(void *) session;
                reason=DPCClientHandshake((SOCKET_TYPE) server_info->file,
                  auth_key,session);
              }
            if (reason != (const char *) NULL)
              {
                (void) ThrowMagickException(exception,GetMagickModule(),
                  CacheError,"DistributedPixelCache","'%s': %s",hostname,
                  reason);
                CLOSE_SOCKET((SOCKET_TYPE) server_info->file);
                server_info->file=(-1);
              }
          }
        WipeDPCKey(auth_key,sizeof(auth_key));
      }
  }
#else
  (void) ThrowMagickException(exception,GetMagickModule(),MissingDelegateError,
    "DelegateLibrarySupportNotBuiltIn","distributed pixel cache '%s'",hostname);
#endif
  hostname=DestroyString(hostname);
  if (server_info->file == -1)
    return(DestroyDistributeCacheInfo(server_info));
  server_info->debug=GetLogEventMask() & CacheEvent ? MagickTrue : MagickFalse;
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
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  if (server_info->file != -1)
    CLOSE_SOCKET((SOCKET_TYPE) server_info->file);
  if (server_info->session != (void *) NULL)
    {
      WipeDPCKey(server_info->session,sizeof(DPCSession));
      server_info->session=RelinquishMagickMemory(server_info->session);
    }
#endif
  server_info->file=(-1);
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
%  create, read, update, or destroy a pixel cache.  It does not return.
%
%  The format of the DistributePixelCacheServer() method is:
%
%      void DistributePixelCacheServer(const int port,ExceptionInfo *exception)
%
%  A description of each parameter follows:
%
%    o port: connect the distributed pixel cache at this port.
%
%    o exception: return any errors or warnings in this structure.
%
*/

#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static MagickBooleanType AcquireDPCHandshake(void)
{
  MagickBooleanType
    status = MagickFalse;

  /*
    Bound the number of connections that have yet to authenticate.
  */
  LockSemaphoreInfo(dpc_semaphore);
  if (dpc_handshakes < DPCMaxHandshakes)
    {
      dpc_handshakes++;
      status=MagickTrue;
    }
  UnlockSemaphoreInfo(dpc_semaphore);
  return(status);
}

static void RelinquishDPCHandshake(void)
{
  LockSemaphoreInfo(dpc_semaphore);
  if (dpc_handshakes != 0)
    dpc_handshakes--;
  UnlockSemaphoreInfo(dpc_semaphore);
}

static MagickBooleanType OpenDistributeCache(Image **cache,
  const uint64_t *arguments,ExceptionInfo *exception)
{
  Image
    *image;

  /*
    Open distributed pixel cache; it replaces any cache this client has open.
  */
  if (*cache != (Image *) NULL)
    *cache=DestroyImageList(*cache);
  /*
    Reject attributes no legitimate client sends.
  */
  if ((arguments[0] != (uint64_t) DirectClass) &&
      (arguments[0] != (uint64_t) PseudoClass))
    return(MagickFalse);
  if (arguments[1] > (uint64_t) LinearGRAYColorspace)
    return(MagickFalse);
  if (arguments[2] > (uint64_t) MAGICK_SSIZE_MAX)
    return(MagickFalse);
  if ((arguments[3] == 0) || (arguments[3] > (uint64_t) MAGICK_SSIZE_MAX) ||
      (arguments[4] == 0) || (arguments[4] > (uint64_t) MAGICK_SSIZE_MAX))
    return(MagickFalse);
  image=AcquireImage((ImageInfo *) NULL);
  if (image == (Image *) NULL)
    return(MagickFalse);
  image->storage_class=(ClassType) arguments[0];
  image->colorspace=(ColorspaceType) arguments[1];
  image->channels=(size_t) arguments[2];
  image->columns=(size_t) arguments[3];
  image->rows=(size_t) arguments[4];
  /*
    The cache must live on this host: this thread is barred from forwarding
    it to another server (see AcquireDistributeCacheInfo()).
  */
  if ((SyncImagePixelCache(image,exception) == MagickFalse) ||
      (GetImagePixelCacheType(image) == DistributedCache))
    {
      image=DestroyImageList(image);
      return(MagickFalse);
    }
  *cache=image;
  return(MagickTrue);
}

static MagickBooleanType GetDistributeCacheRegion(const Image *image,
  const uint64_t *arguments,const size_t per_pixel,RectangleInfo *region,
  MagickSizeType *length)
{
  size_t
    extent = 0,
    pixels = 0;

  /*
    The region must lie inside the image and the transfer must be exactly
    width*height elements.
  */
  if (image == (const Image *) NULL)
    return(MagickFalse);
  if ((arguments[0] == 0) || (arguments[0] > (uint64_t) image->columns) ||
      (arguments[1] == 0) || (arguments[1] > (uint64_t) image->rows))
    return(MagickFalse);
  if ((arguments[2] > ((uint64_t) image->columns-arguments[0])) ||
      (arguments[3] > ((uint64_t) image->rows-arguments[1])))
    return(MagickFalse);
  if (HeapOverflowSanityCheckGetSize((size_t) arguments[0],(size_t)
       arguments[1],&pixels) != MagickFalse)
    return(MagickFalse);
  if (HeapOverflowSanityCheckGetSize(pixels,per_pixel,&extent) != MagickFalse)
    return(MagickFalse);
  if (((MagickSizeType) extent > (MagickSizeType) MAGICK_SSIZE_MAX) ||
      (arguments[4] != (uint64_t) extent))
    return(MagickFalse);
  region->width=(size_t) arguments[0];
  region->height=(size_t) arguments[1];
  region->x=(ssize_t) arguments[2];
  region->y=(ssize_t) arguments[3];
  *length=(MagickSizeType) extent;
  return(MagickTrue);
}

static MagickBooleanType ReadDistributeCacheIndexes(SOCKET_TYPE file,
  DPCSession *session,Image *image,const unsigned char *request,
  const uint64_t *arguments,ExceptionInfo *exception)
{
  const IndexPacket
    *indexes;

  const PixelPacket
    *p;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  RectangleInfo
    region;

  /*
    Read distributed pixel cache indexes.
  */
  if (GetDistributeCacheRegion(image,arguments,sizeof(IndexPacket),&region,
        &length) == MagickFalse)
    return(MagickFalse);
  p=GetVirtualPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (p == (const PixelPacket *) NULL)
    return(MagickFalse);
  indexes=GetVirtualIndexQueue(image);
  if (indexes == (const IndexPacket *) NULL)
    return(MagickFalse);
  count=SendDPCPixels(file,&session->send,request,length,
    (const unsigned char *) indexes);
  return(count == (MagickOffsetType) length ? MagickTrue : MagickFalse);
}

static MagickBooleanType ReadDistributeCachePixels(SOCKET_TYPE file,
  DPCSession *session,Image *image,const unsigned char *request,
  const uint64_t *arguments,ExceptionInfo *exception)
{
  const PixelPacket
    *p;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  RectangleInfo
    region;

  /*
    Read distributed pixel cache pixels.
  */
  if (GetDistributeCacheRegion(image,arguments,sizeof(PixelPacket),&region,
        &length) == MagickFalse)
    return(MagickFalse);
  p=GetVirtualPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (p == (const PixelPacket *) NULL)
    return(MagickFalse);
  count=SendDPCPixels(file,&session->send,request,length,
    (const unsigned char *) p);
  return(count == (MagickOffsetType) length ? MagickTrue : MagickFalse);
}

static MagickBooleanType WriteDistributeCacheIndexes(SOCKET_TYPE file,
  DPCSession *session,Image *image,const unsigned char *request,
  const uint64_t *arguments,ExceptionInfo *exception)
{
  IndexPacket
    *indexes;

  MagickOffsetType
    count;

  MagickSizeType
    length;

  PixelPacket
    *q;

  RectangleInfo
    region;

  /*
    Write distributed pixel cache indexes.
  */
  if (GetDistributeCacheRegion(image,arguments,sizeof(IndexPacket),&region,
        &length) == MagickFalse)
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
  count=ReceiveDPCPixels(file,&session->receive,request,length,
    (unsigned char *) indexes);
  if (count != (MagickOffsetType) length)
    return(MagickFalse);
  return(SyncAuthenticPixels(image,exception));
}

static MagickBooleanType WriteDistributeCachePixels(SOCKET_TYPE file,
  DPCSession *session,Image *image,const unsigned char *request,
  const uint64_t *arguments,ExceptionInfo *exception)
{
  MagickOffsetType
    count;

  MagickSizeType
    length;

  PixelPacket
    *q;

  RectangleInfo
    region;

  /*
    Write distributed pixel cache pixels.
  */
  if (GetDistributeCacheRegion(image,arguments,sizeof(PixelPacket),&region,
        &length) == MagickFalse)
    return(MagickFalse);
  q=GetAuthenticPixels(image,region.x,region.y,region.width,region.height,
    exception);
  if (q == (PixelPacket *) NULL)
    return(MagickFalse);
  count=ReceiveDPCPixels(file,&session->receive,request,length,
    (unsigned char *) q);
  if (count != (MagickOffsetType) length)
    return(MagickFalse);
  return(SyncAuthenticPixels(image,exception));
}

static HANDLER_RETURN_TYPE DistributePixelCacheClient(void *client_arg)
{
  DPCClientInfo
    *client_info = (DPCClientInfo *) client_arg;

  DPCSession
    session;

  ExceptionInfo
    *exception;

  Image
    *image = (Image *) NULL;

  MagickBooleanType
    status;

  MagickOffsetType
    count;

  size_t
    i;

  SOCKET_TYPE
    client_socket;

  uint64_t
    arguments[DPCRequestArguments];

  unsigned char
    command,
    frame[DPCRequestExtent+DPCTagExtent],
    reply[DPCReplyExtent];

  /*
    Authenticate the client.  Never call ThrowFatalException here: a worker
    thread must not be able to terminate the whole server.
  */
  client_socket=client_info->file;
  status=DPCServerHandshake(client_socket,client_info->auth_key,&session);
  WipeDPCKey(client_info,sizeof(*client_info));
  client_info=(DPCClientInfo *) RelinquishMagickMemory(client_info);
  RelinquishDPCHandshake();
  if (status == MagickFalse)
    {
      if (IsEventLogging() != MagickFalse)
        (void) LogMagickEvent(CacheEvent,GetMagickModule(),
          "distributed pixel cache: client failed to authenticate");
      WipeDPCKey(&session,sizeof(session));
      CLOSE_SOCKET(client_socket);
      return(HANDLER_RETURN_VALUE);
    }
  /*
    Mark this thread so pixel caches it opens are never forwarded to another
    (or this very) server.
  */
  (void) SetMagickThreadValue(dpc_server_key,(const void *) &dpc_server_key);
  exception=AcquireExceptionInfo();
  /*
    Command loop.
  */
  for ( ; ; )
  {
    /*
      A client may sit idle between requests for as long as it likes, but
      once a request starts it must arrive promptly.
    */
    status=MagickFalse;
    command='\0';
    ClearMagickException(exception);
    (void) SetSocketTimeout(client_socket,SO_RCVTIMEO,0.0);
    count=dpc_receive(client_socket,1,frame);
    if (count != 1)
      break;
    count=dpc_receive_deadline(client_socket,sizeof(frame)-1,frame+1,
      DPCCommandTimeout,DPCIOTimeout);
    if ((count != (MagickOffsetType) (sizeof(frame)-1)) ||
        (VerifyDPCMessage(&session.receive,frame,DPCRequestExtent) ==
         MagickFalse))
      break;  /* not authentic: say nothing */
    command=frame[0];
    for (i=0; i < DPCRequestArguments; i++)
      arguments[i]=DecodeDPCInteger(frame+1+8*i);
    switch (command)
    {
      case 'o':
      {
        status=OpenDistributeCache(&image,arguments,exception);
        break;
      }
      case 'r':
      {
        status=ReadDistributeCachePixels(client_socket,&session,image,frame,
          arguments,exception);
        break;
      }
      case 'R':
      {
        status=ReadDistributeCacheIndexes(client_socket,&session,image,frame,
          arguments,exception);
        break;
      }
      case 'w':
      {
        status=WriteDistributeCachePixels(client_socket,&session,image,frame,
          arguments,exception);
        break;
      }
      case 'W':
      {
        status=WriteDistributeCacheIndexes(client_socket,&session,image,frame,
          arguments,exception);
        break;
      }
      case 'd':
      {
        status=image != (Image *) NULL ? MagickTrue : MagickFalse;
        break;
      }
      default:
        break;
    }
    /*
      A successful read is answered with pixels; everything else, and
      anything that fails, with a reply.  A failed client is dropped.
    */
    if ((status == MagickFalse) || ((command != 'r') && (command != 'R')))
      {
        reply[0]=command;
        reply[1]=status != MagickFalse ? 1 : 0;
        if (SendDPCMessage(client_socket,&session.send,reply,sizeof(reply)) ==
            MagickFalse)
          status=MagickFalse;
      }
    if ((status == MagickFalse) || (command == 'd'))
      {
        if ((status == MagickFalse) && (IsEventLogging() != MagickFalse))
          (void) LogMagickEvent(CacheEvent,GetMagickModule(),
            "distributed pixel cache: request '%c' failed, client dropped",
            ((command >= ' ') && (command <= '~')) ? command : '?');
        break;
      }
  }
  WipeDPCKey(&session,sizeof(session));
  CLOSE_SOCKET(client_socket);
  if (image != (Image *) NULL)
    image=DestroyImageList(image);
  exception=DestroyExceptionInfo(exception);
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
    service[MagickPathExtent];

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
    hint,
    *p,
    *result;

  unsigned char
    auth_key[DPCKeyExtent];

  /*
    Launch distributed pixel cache server.
  */
  assert(exception != (ExceptionInfo *) NULL);
  assert(exception->signature == MagickCoreSignature);
  magick_unreferenced(exception);
  if ((port <= 0) || (port > 65535))
    ThrowFatalException(CacheFatalError,"UnableToBind");
  /*
    Fail fast in the main thread when no shared secret is configured, and
    hash the secret once rather than for every connection.
  */
  if (AcquireDPCAuthenticationKey(auth_key) == MagickFalse)
    ThrowFatalException(CacheFatalError,"shared secret required");
  if (dpc_semaphore == (SemaphoreInfo *) NULL)
    ActivateSemaphoreInfo(&dpc_semaphore);
  LockSemaphoreInfo(dpc_semaphore);
  if (dpc_server_active == MagickFalse)
    dpc_server_active=CreateMagickThreadKey(&dpc_server_key,
      (void (*)(void *)) NULL);
  status=dpc_server_active != MagickFalse ? 0 : -1;
  UnlockSemaphoreInfo(dpc_semaphore);
  if (status != 0)
    ThrowFatalException(CacheFatalError,"UnableToListen");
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
  (void) pthread_attr_init(&attributes);
  (void) pthread_attr_setdetachstate(&attributes,PTHREAD_CREATE_DETACHED);
#endif
  for ( ; ; )
  {
    DPCClientInfo
      *client_info;

    SOCKET_TYPE
      client_socket;

    client_socket=accept(server_socket,(struct sockaddr *) NULL,
      (socklen_t *) NULL);
    if (client_socket == DPC_INVALID_SOCKET)
      {
        /*
          Do not spin when descriptors or memory are exhausted.
        */
        if (GetSocketError() != DPC_EINTR)
          MagickDelay(DPCAcceptDelay);
        continue;
      }
    client_info=(DPCClientInfo *) NULL;
    if (AcquireDPCHandshake() != MagickFalse)
      {
        client_info=(DPCClientInfo *) AcquireMagickMemory(sizeof(*client_info));
        if (client_info == (DPCClientInfo *) NULL)
          RelinquishDPCHandshake();
      }
    if (client_info == (DPCClientInfo *) NULL)
      {
        CLOSE_SOCKET(client_socket);  /* too busy */
        continue;
      }
    client_info->file=client_socket;
    (void) memcpy(client_info->auth_key,auth_key,sizeof(auth_key));
    ConfigureDPCSocket(client_socket);
    status=0;
    if ((SetSocketTimeout(client_socket,SO_RCVTIMEO,DPCIOTimeout) != 0) ||
        (SetSocketTimeout(client_socket,SO_SNDTIMEO,DPCIOTimeout) != 0))
      status=(-1);
#if defined(MAGICKCORE_HAVE_WINSOCK2)
    if (status == 0)
      {
        thread=CreateThread((LPSECURITY_ATTRIBUTES) NULL,0,
          DistributePixelCacheClient,(void *) client_info,0,&threadID);
        if (thread == (HANDLE) NULL)
          status=(-1);
        else
          (void) CloseHandle(thread);  /* detach: no handle leak per client */
      }
#else
    if (status == 0)
      status=pthread_create(&thread_id,&attributes,DistributePixelCacheClient,
        (void *) client_info);
#endif
    if (status != 0)
      {
        WipeDPCKey(client_info,sizeof(*client_info));
        client_info=(DPCClientInfo *) RelinquishMagickMemory(client_info);
        RelinquishDPCHandshake();
        CLOSE_SOCKET(client_socket);
      }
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

#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
static DPCSession *GetDPCSession(DistributeCacheInfo *server_info)
{
  DPCSession
    *session = (DPCSession *) server_info->session;

  /*
    Once a transfer has failed the stream is out of sync: fail fast rather
    than block on bytes that will never arrive.
  */
  if ((session == (DPCSession *) NULL) || (server_info->file == -1) ||
      (session->failed != MagickFalse))
    return((DPCSession *) NULL);
  return(session);
}

static MagickBooleanType SendDPCRequest(DistributeCacheInfo *server_info,
  DPCSession *session,const unsigned char command,const uint64_t *arguments,
  unsigned char *request)
{
  size_t
    i;

  /*
    Serialize and send a request; integers are 64-bit little-endian.
  */
  request[0]=command;
  for (i=0; i < DPCRequestArguments; i++)
    EncodeDPCInteger(arguments[i],request+1+8*i);
  if (SendDPCMessage((SOCKET_TYPE) server_info->file,&session->send,request,
        DPCRequestExtent) == MagickFalse)
    {
      session->failed=MagickTrue;
      return(MagickFalse);
    }
  return(MagickTrue);
}

static MagickBooleanType ReceiveDPCReply(DistributeCacheInfo *server_info,
  DPCSession *session,const unsigned char command)
{
  MagickOffsetType
    count;

  unsigned char
    frame[DPCReplyExtent+DPCTagExtent];

  /*
    Receive the server's authenticated answer to an open, write, or destroy
    request.
  */
  count=dpc_receive((SOCKET_TYPE) server_info->file,sizeof(frame),frame);
  if ((count != (MagickOffsetType) sizeof(frame)) ||
      (VerifyDPCMessage(&session->receive,frame,DPCReplyExtent) ==
       MagickFalse) || (frame[0] != command))
    {
      session->failed=MagickTrue;
      return(MagickFalse);
    }
  if (frame[1] != 1)
    {
      session->failed=MagickTrue;  /* the server drops us after a failure */
      return(MagickFalse);
    }
  return(MagickTrue);
}

static MagickBooleanType SendDPCRegionRequest(DistributeCacheInfo *server_info,
  DPCSession *session,const unsigned char command,const RectangleInfo *region,
  const MagickSizeType length,unsigned char *request)
{
  uint64_t
    arguments[DPCRequestArguments];

  if ((region->x < 0) || (region->y < 0) ||
      (length > (MagickSizeType) MAGICK_SSIZE_MAX))
    return(MagickFalse);
  arguments[0]=(uint64_t) region->width;
  arguments[1]=(uint64_t) region->height;
  arguments[2]=(uint64_t) region->x;
  arguments[3]=(uint64_t) region->y;
  arguments[4]=(uint64_t) length;
  return(SendDPCRequest(server_info,session,command,arguments,request));
}

static MagickOffsetType ReadDPCRegion(DistributeCacheInfo *server_info,
  const unsigned char command,const RectangleInfo *region,
  const MagickSizeType length,unsigned char *pixels)
{
  DPCSession
    *session;

  MagickOffsetType
    count;

  unsigned char
    request[DPCRequestExtent];

  session=GetDPCSession(server_info);
  if (session == (DPCSession *) NULL)
    return(-1);
  if (SendDPCRegionRequest(server_info,session,command,region,length,
        request) == MagickFalse)
    return(-1);
  count=ReceiveDPCPixels((SOCKET_TYPE) server_info->file,&session->receive,
    request,length,pixels);
  if (count != (MagickOffsetType) length)
    session->failed=MagickTrue;
  return(count);
}

static MagickOffsetType WriteDPCRegion(DistributeCacheInfo *server_info,
  const unsigned char command,const RectangleInfo *region,
  const MagickSizeType length,const unsigned char *pixels)
{
  DPCSession
    *session;

  MagickOffsetType
    count;

  unsigned char
    request[DPCRequestExtent];

  session=GetDPCSession(server_info);
  if (session == (DPCSession *) NULL)
    return(-1);
  if (SendDPCRegionRequest(server_info,session,command,region,length,
        request) == MagickFalse)
    return(-1);
  count=SendDPCPixels((SOCKET_TYPE) server_info->file,&session->send,request,
    length,pixels);
  if (count != (MagickOffsetType) length)
    {
      session->failed=MagickTrue;
      return(-1);
    }
  /*
    The write only counts once the server confirms that it verified and
    stored the pixels.
  */
  if (ReceiveDPCReply(server_info,session,command) == MagickFalse)
    return(-1);
  return(count);
}
#endif

MagickPrivate MagickBooleanType OpenDistributePixelCache(
  DistributeCacheInfo *server_info,Image *image)
{
  /*
    Open distributed pixel cache.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(image != (Image *) NULL);
  assert(image->signature == MagickCoreSignature);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  {
    DPCSession
      *session;

    uint64_t
      arguments[DPCRequestArguments];

    unsigned char
      request[DPCRequestExtent];

    /*
      Serialize image attributes (see ValidatePixelCacheMorphology()).
    */
    session=GetDPCSession(server_info);
    if (session == (DPCSession *) NULL)
      return(MagickFalse);
    arguments[0]=(uint64_t) image->storage_class;
    arguments[1]=(uint64_t) image->colorspace;
    arguments[2]=(uint64_t) image->channels;
    arguments[3]=(uint64_t) image->columns;
    arguments[4]=(uint64_t) image->rows;
    if (SendDPCRequest(server_info,session,'o',arguments,request) ==
        MagickFalse)
      return(MagickFalse);
    return(ReceiveDPCReply(server_info,session,'o'));
  }
#else
  return(MagickFalse);
#endif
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
%  of the distributed pixel cache.  It returns length, or -1 if the indexes
%  could not be read and authenticated.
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
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(indexes != (unsigned char *) NULL);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  return(ReadDPCRegion(server_info,'R',region,length,indexes));
#else
  magick_unreferenced(length);
  return(-1);
#endif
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
%  the distributed pixel cache.  It returns length, or -1 if the pixels could
%  not be read and authenticated.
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
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(pixels != (unsigned char *) NULL);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  return(ReadDPCRegion(server_info,'r',region,length,pixels));
#else
  magick_unreferenced(length);
  return(-1);
#endif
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
  /*
    Delete distributed pixel cache.
  */
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  {
    DPCSession
      *session;

    MagickBooleanType
      status;

    uint64_t
      arguments[DPCRequestArguments] = { 0, 0, 0, 0, 0 };

    unsigned char
      request[DPCRequestExtent];

    session=GetDPCSession(server_info);
    if (session == (DPCSession *) NULL)
      return(MagickFalse);
    if (SendDPCRequest(server_info,session,'d',arguments,request) ==
        MagickFalse)
      return(MagickFalse);
    /*
      Do not let a server that never answers stall the teardown.
    */
    (void) SetSocketTimeout((SOCKET_TYPE) server_info->file,SO_RCVTIMEO,
      DPCCommandTimeout);
    status=ReceiveDPCReply(server_info,session,'d');
    session->failed=MagickTrue;  /* the server closes after a destroy */
    return(status);
  }
#else
  return(MagickFalse);
#endif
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
%  region of the distributed pixel cache.  It returns length, or -1 if the
%  server did not confirm that it stored the indexes.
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
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(indexes != (unsigned char *) NULL);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  return(WriteDPCRegion(server_info,'W',region,length,indexes));
#else
  magick_unreferenced(length);
  return(-1);
#endif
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
%  region of the distributed pixel cache.  It returns length, or -1 if the
%  server did not confirm that it stored the pixels.
%
%  The format of the WriteDistributePixelCachePixels method is:
%
%      MagickOffsetType WriteDistributePixelCachePixels(
%        DistributeCacheInfo *server_info,const RectangleInfo *region,
%        const MagickSizeType length,
%        const unsigned char *magick_restrict pixels)
%
%  A description of each parameter follows:
%
%    o server_info: the distributed cache info.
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
  assert(server_info != (DistributeCacheInfo *) NULL);
  assert(server_info->signature == MagickCoreSignature);
  assert(region != (RectangleInfo *) NULL);
  assert(pixels != (const unsigned char *) NULL);
#if defined(MAGICKCORE_HAVE_DISTRIBUTE_CACHE)
  return(WriteDPCRegion(server_info,'w',region,length,pixels));
#else
  magick_unreferenced(length);
  return(-1);
#endif
}
