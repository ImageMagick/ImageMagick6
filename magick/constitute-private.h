/*
  Copyright @ 1999 ImageMagick Studio LLC, a non-profit organization
  dedicated to making software imaging solutions freely available.

  You may not use this file except in compliance with the License.  You may
  obtain a copy of the License at

    https://imagemagick.org/license/

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.

  magick private image constitute methods.
*/
#ifndef MAGICKCORE_CONSTITUTE_PRIVATE_H
#define MAGICKCORE_CONSTITUTE_PRIVATE_H

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#include "magick/constitute.h"
#include "magick/exception.h"
#include "magick/log.h"
#include "magick/option.h"
#include "magick/policy.h"
#include "magick/policy-private.h"
#include "magick/string_.h"
#include "magick/utility.h"

#define MagickExternalReferencesOption  "mvg:external-references"

static inline MagickBooleanType IsExternalReferenceAuthorized(
  const ImageInfo *image_info)
{
  const char
    *option;

  assert(image_info != (const ImageInfo *) NULL);
  assert(image_info->signature == MagickCoreSignature);
  option=GetImageOption(image_info,"svg:external-references");
  if (option == (const char *) NULL)
    option=GetImageOption(image_info,MagickExternalReferencesOption);
  if ((option == (const char *) NULL) || (IsStringTrue(option) == MagickFalse))
    return(MagickFalse);
  return(IsRightsAuthorizedByName(SystemPolicyDomain,"svg",ReadPolicyRights,
    "external-references"));
}

static inline MagickBooleanType IsAllowedCoder(const char *coder)
{
  static const char
    *allowed_coders[] = {
     "MPR",
     "MPRI",
     NULL
   };

  const char **p = allowed_coders;
  while (*p != NULL)
  {
    if (LocaleCompare(coder,*p) == 0)
      return(MagickTrue);
    p++;
  }
  return(MagickFalse);
}

static inline MagickBooleanType CheckCoderDepth(ImageInfo *image_info,
  ExceptionInfo *exception)
{
#define MagickMaxCoderDepth  128

  if (image_info->coder_depth++ >= MagickMaxCoderDepth)
    {
      errno=EPERM;
      (void) ThrowMagickException(exception,GetMagickModule(),OptionError,
        "ImageNestedTooDeeply","`%s'",image_info->filename);
      return(MagickFalse);
    }
  return(MagickTrue);
}

static inline Image *StrictReadImage(ImageInfo *image_info,
  ExceptionInfo *exception)
{
  char
    magic[MagickPathExtent];

  if (CheckCoderDepth(image_info,exception) == MagickFalse)
    return((Image *) NULL);
  (void) GetPathComponent(image_info->filename,MagickPath,magic);
  if (*magic != '\0')
    {
      LocaleUpper(magic);
      if (IsAllowedCoder(magic) != MagickFalse)
        return(ReadImage(image_info,exception));
      else
        {
          (void) ThrowMagickException(exception,GetMagickModule(),OptionError,
            "ExplicitCoderNotAllowed","`%s'",image_info->filename);
          return((Image *) NULL);
        }
    }
  if (IsPathAuthorized(ReadPolicyRights,image_info->filename) == MagickFalse)
    {
      (void) ThrowMagickException(exception,GetMagickModule(),PolicyError,
        "NotAuthorized","`%s'",image_info->filename);
      errno=EPERM;
      return((Image *) NULL);
    }
  if (IsPathAccessible(image_info->filename) == MagickFalse)
    {
      (void) ThrowMagickException(exception,GetMagickModule(),FileOpenError,
        "UnableToOpenFile","`%s'",image_info->filename);
      return((Image *) NULL);
    }
  return(ReadImage(image_info,exception));
}

static inline Image *StrictReadInlineImage(ImageInfo *image_info,
  const char *content,ExceptionInfo *exception)
{
  if (CheckCoderDepth(image_info,exception) == MagickFalse)
    return((Image *) NULL);
  return(ReadInlineImage(image_info,content,exception));
}

#if defined(__cplusplus) || defined(c_plusplus)
}
#endif

#endif
