/*
  Copyright 1999 ImageMagick Studio LLC, a non-profit organization
  dedicated to making software imaging solutions freely available.

  You may not use this file except in compliance with the License.  You may
  obtain a copy of the License at

    https://imagemagick.org/license/

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.

  MagickCore image resampling private methods.
*/
#ifndef MAGICKCORE_RESAMPLE_PRIVATE_H
#define MAGICKCORE_RESAMPLE_PRIVATE_H

#include <string.h>
#include "magick/thread-private.h"

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

static inline ResampleFilter **DestroyResampleFilterTLS(ResampleFilter **filter)
{
  ssize_t
    i;

  assert(filter != (ResampleFilter **) NULL);
  /*
    The array is NULL terminated (see AcquireResampleFilterTLS()), so the
    thread resource limit changing between acquire and destroy can neither
    leak filters nor read past the end of the array.
  */
  for (i=0; filter[i] != (ResampleFilter *) NULL; i++)
    filter[i]=DestroyResampleFilter(filter[i]);
  filter=(ResampleFilter **) RelinquishAlignedMemory(filter);
  return(filter);
}

static inline ResampleFilter **AcquireResampleFilterTLS(const Image *image,
  const VirtualPixelMethod method,const MagickBooleanType interpolate,
  size_t *number_slots,ExceptionInfo *exception)
{
  ssize_t
    i;

  ResampleFilter
    **filter;

  /*
    One extra slot holds the NULL sentinel used by DestroyResampleFilterTLS().
  */
  *number_slots=GetMagickThreadSlotCount(sizeof(*filter));
  filter=(ResampleFilter **) AcquireAlignedMemory(*number_slots+1,
    sizeof(*filter));
  if (filter == (ResampleFilter **) NULL)
    ThrowFatalException(ResourceLimitFatalError,"MemoryAllocationFailed");
  (void) memset(filter,0,(*number_slots+1)*sizeof(*filter));
  for (i=0; i < (ssize_t) *number_slots; i++)
  {
    filter[i]=AcquireResampleFilter(image,exception);
    if (method != UndefinedVirtualPixelMethod)
      (void) SetResampleFilterVirtualPixelMethod(filter[i],method);
    if (interpolate != MagickFalse)
      SetResampleFilter(filter[i],PointFilter,1.0);
  }
  return(filter);
}

#if defined(__cplusplus) || defined(c_plusplus)
}
#endif

#endif
