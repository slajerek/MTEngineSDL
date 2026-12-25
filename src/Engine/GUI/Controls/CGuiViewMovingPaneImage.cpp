#include "CGuiMain.h"
#include "SYS_Defs.h"
#include "DBG_Log.h"
#include "CGuiViewMovingPaneImage.h"
#include "SYS_KeyCodes.h"
#include "VID_ImageBinding.h"
#include "CRenderShader.h"

CGuiViewMovingPaneImage::CGuiViewMovingPaneImage(const char *name, float posX, float posY, float posZ, float sizeX, float sizeY)
: CGuiViewMovingPane(name, posX, posY, posZ, sizeX, sizeY, 1, 1)
{
	this->font = NULL;
	this->fontScale = 0.11f;
	
	//
	shouldDeallocImage = false;
	
	rasterWidth = 0;
	rasterHeight = 0;
	
	imageData = NULL;
	image = NULL;
	shader = NULL;

	imageChanged = false;	
	// derived constructor should load image and call InitImage()
}

CGuiViewMovingPaneImage::CGuiViewMovingPaneImage(const char *name, float posX, float posY, float posZ, float sizeX, float sizeY, const char *titleI18nKey, const char *stableId)
: CGuiViewMovingPane(name, posX, posY, posZ, sizeX, sizeY, 1, 1, titleI18nKey, stableId)
{
	this->font = NULL;
	this->fontScale = 0.11f;

	shouldDeallocImage = false;

	rasterWidth = 0;
	rasterHeight = 0;

	imageData = NULL;
	image = NULL;
	shader = NULL;

	imageChanged = false;
}

bool CGuiViewMovingPaneImage::IsInside(float x, float y)
{
	return IsInsideWindowInnerRect(x, y);
}

bool CGuiViewMovingPaneImage::IsInsideView(float x, float y)
{
	return IsInsideWindowInnerRect(x, y);
}

void CGuiViewMovingPaneImage::InitPane()
{
	InitImage();
}

void CGuiViewMovingPaneImage::InitImage()
{
	imageData = NULL;

	RefreshEmulatorScreenImageData();

	if (imageData == NULL)
		return;

	shouldDeallocImage = true;
	image = new CSlrImage(true, false);
	image->LoadImageForRebinding(imageData, RESOURCE_PRIORITY_STATIC);
	VID_PostImageBinding(image, NULL, BINDING_MODE_DONT_FREE_IMAGEDATA);

	renderTextureStartX = 0.0f;
	renderTextureEndX = ((float)paneWidth / (float)rasterWidth);
	renderTextureStartY = 0.0f;
	renderTextureEndY = ((float)paneHeight / (float)rasterHeight);

	// Symmetric with SetImage / SetImageData (line 170, 210): lock the
	// host window's aspect ratio to the image pane so it can't be
	// free-stretched. Without this, subclasses that use InitImage() —
	// the same path RefreshEmulatorScreenImageData runs through —
	// would render undistorted on open but distort under any user
	// resize.
	if (paneHeight > 0)
		SetKeepAspectRatio(true, (float)paneWidth / (float)paneHeight);
}

void CGuiViewMovingPaneImage::RefreshEmulatorScreenImageData()
{
	imageData = NULL;
//	CreateEmptyImageData(256, 256);
}

bool CGuiViewMovingPaneImage::UpdateImageData()
{
	// this is virtual method to fill changed image data, returns true when image was changed.
	return imageChanged;
}

void CGuiViewMovingPaneImage::CreateEmptyImageData(int imageWidth, int imageHeight)
{
	// images
	this->paneWidth = imageWidth;
	this->paneHeight = imageHeight;
	
	rasterWidth = NextPow2(imageWidth);
	rasterHeight = NextPow2(imageHeight);
	imageData = new CImageData(rasterWidth, rasterHeight, IMG_TYPE_RGBA);
	imageData->AllocImage(false, true);
}

CGuiViewMovingPaneImage::~CGuiViewMovingPaneImage()
{
	
}

void CGuiViewMovingPaneImage::SetImageData(CImageData *imageIn)
{
	// imageIn, not the MEMBER imageData. This passed the member for years, so
	// the one-argument overload re-set whatever the pane already held and
	// silently dropped the caller's image -- a no-op that looked like a set.
	SetImageData(imageIn, true);
}

void CGuiViewMovingPaneImage::SetImageData(CImageData *imageIn, bool clearZoom)
{
	guiMain->LockMutex();
	
	if (this->image && shouldDeallocImage)
	{
		VID_PostImageDealloc(this->image);
	}
	this->image = NULL;
	
	if (this->imageData)
		delete this->imageData;
	this->imageData = NULL;
	
	if (imageIn == NULL)
	{
		guiMain->UnlockMutex();
		return;
	}

	// The copy is over the PIXELS (copyW x copyH); the pane is in picture
	// pixels. They differ only for a DCT-scaled decode (imageIn->sourceWidth
	// > 0, JPEG decimation D-4), whose source size the internal image then
	// carries, so SetRotationQuarters measures in it too. For every other
	// image the pane is the pixel size, exactly as before.
	const int copyW = imageIn->width;
	const int copyH = imageIn->height;
	const bool decimated = (imageIn->sourceWidth > 0 && imageIn->sourceHeight > 0);
	this->paneWidth = decimated ? imageIn->sourceWidth : copyW;
	this->paneHeight = decimated ? imageIn->sourceHeight : copyH;
	
	rasterWidth = NextPow2(copyW);
	rasterHeight = NextPow2(copyH);
	imageData = new CImageData(rasterWidth, rasterHeight, IMG_TYPE_RGBA);
	imageData->AllocImage(false, true);
	
	for (int x = 0; x < copyW; x++)
	{
		for (int y = 0; y < copyH; y++)
		{
			u8 r,g,b,a;
			imageIn->GetPixel(x, y, &r, &g, &b, &a);
			imageData->SetPixel(x, y, r, g, b, a);
		}
	}

	shouldDeallocImage = true;
	image = new CSlrImage(true, false);
	image->LoadImageForRebinding(imageData, RESOURCE_PRIORITY_STATIC);
	if (decimated)
	{
		image->sourceWidth = (float)imageIn->sourceWidth;
		image->sourceHeight = (float)imageIn->sourceHeight;
	}
	
	VID_PostImageBinding(image, NULL, BINDING_MODE_DONT_FREE_IMAGEDATA);

	renderTextureStartX = 0.0f;
	renderTextureEndX = ((float)copyW / (float)rasterWidth);
	renderTextureStartY = 0.0f;
	renderTextureEndY = ((float)copyH / (float)rasterHeight);

	if (clearZoom)
	{
		ClearZoom();
	}
	
	SetKeepAspectRatio(true, imageIn->width / imageIn->height);

	guiMain->UnlockMutex();
}

void CGuiViewMovingPaneImage::SetImage(CSlrImage *setImage)
{
	SetImage(setImage, true);
}

void CGuiViewMovingPaneImage::SetImage(CSlrImage *setImage, bool clearZoom)
{
	guiMain->LockMutex();
	if (shouldDeallocImage && this->image)
	{
		VID_PostImageDealloc(this->image);
	}

	// we are not owner of this image
	shouldDeallocImage = false;
	this->image = setImage;
	
	if (image)
	{
		// Pane space is measured in PICTURE pixels: SourceWidth/Height, which
		// is width/height for every image that was not decimated (so every
		// host that never decodes scaled sees exactly today's pane), and the
		// file's own size for a DCT-scaled decode -- whose texture is smaller,
		// but whose UVs below are texture-space and still cover it whole.
		paneWidth = (int)image->SourceWidth();
		paneHeight = (int)image->SourceHeight();
		// Pane space is display-oriented: an odd quarter turn swaps the
		// dimensions the host fits/zooms against (see SetRotationQuarters).
		if (rotationQuarters & 1)
		{
			paneWidth  = (int)image->SourceHeight();
			paneHeight = (int)image->SourceWidth();
		}
		rasterWidth = image->rasterWidth;
		rasterHeight = image->rasterHeight;

		// Use the image's own UV layout rather than recomputing it from
		// paneWidth/rasterWidth. The POT ratio is only correct for images
		// uploaded POT-padded (CSlrImage::LoadImage). Images uploaded at
		// original pixel dimensions (CSlrImage::LoadImageForRebinding) cover
		// the full [0,1] range, and recomputing the ratio here would sample
		// only the top-left paneWidth/rasterWidth of the texture, cropping and
		// stretching the image. defaultTex* is set correctly by both paths.
		renderTextureStartX = image->defaultTexStartX;
		renderTextureEndX   = image->defaultTexEndX;
		renderTextureStartY = image->defaultTexStartY;
		renderTextureEndY   = image->defaultTexEndY;
	}
	else
	{
		renderTextureStartX = 0.0f;
		renderTextureEndX   = 1.0f;
		renderTextureStartY = 0.0f;
		renderTextureEndY   = 1.0f;
	}

	if (clearZoom)
	{
		ClearZoom();
	}

	SetKeepAspectRatio(true, paneWidth / paneHeight);

	guiMain->UnlockMutex();
}

void CGuiViewMovingPaneImage::SetRotationQuarters(int quarterTurns)
{
	rotationQuarters = ((quarterTurns % 4) + 4) % 4;
	if (image)
	{
		// Recomputed from the image rather than swapped in place, so repeated
		// calls with the same value are idempotent. In picture pixels, as
		// SetImage (SourceWidth == width for an image that was not decimated).
		if (rotationQuarters & 1)
		{
			paneWidth  = (int)image->SourceHeight();
			paneHeight = (int)image->SourceWidth();
		}
		else
		{
			paneWidth  = (int)image->SourceWidth();
			paneHeight = (int)image->SourceHeight();
		}
	}
}

void CGuiViewMovingPaneImage::RefreshRenderTextureParameters()
{
	// An image handed in by SetImage (not owned) carries its own UV layout,
	// exactly as SetImage reads it: pane/raster is texture space only when
	// the pane IS the pixel buffer (InitImage / CreateEmptyImageData /
	// SetImageData, which own their image). For a SetImage'd image the pane
	// may be in picture pixels (a DCT-scaled decode, JPEG decimation D-4) or
	// the texture may be uploaded unpadded (LoadImageForRebinding), and
	// pane/raster would stretch or crop it.
	if (image != NULL && !shouldDeallocImage)
	{
		renderTextureStartX = image->defaultTexStartX;
		renderTextureEndX   = image->defaultTexEndX;
		renderTextureStartY = image->defaultTexStartY;
		renderTextureEndY   = image->defaultTexEndY;
		return;
	}
	renderTextureStartX = 0.0f;
	renderTextureEndX = ((float)paneWidth / (float)rasterWidth);
	renderTextureStartY = 0.0f;
	renderTextureEndY = ((float)paneHeight / (float)rasterHeight);
}

void CGuiViewMovingPaneImage::SetImageKeepAspect(CSlrImage *setImage)
{
	SetImageKeepAspect(setImage, true);
}

void CGuiViewMovingPaneImage::SetImageKeepAspect(CSlrImage *setImage, bool clearZoom)
{
//	LOGD("CGuiViewMovingPaneImage::SetImageKeepAspect: setImage=%x width=%f height=%f aspect=%f", setImage, setImage->width, setImage->height, (setImage->width / setImage->height));
	SetImage(setImage, clearZoom);
	if (setImage != NULL)
	{
		SetKeepAspectRatio(true, paneWidth / paneHeight);
	}
}

void CGuiViewMovingPaneImage::RenderMovingPane()
{
}

void CGuiViewMovingPaneImage::RenderImGui()
{
//	if (image == NULL)
//		return;
	
	PreRenderImGui();
	
//	frameCounter++;
		
//	float gap = 1.0f;
	
//	BlitRectangle(posX-gap, posY-gap, -1, sizeX+gap*2, sizeY+gap*2, 0.3, 0.3, 0.3, 0.7f);
	
	// blit
	
//	VID_SetClipping(posX, posY, sizeX, sizeY);
	
	
	//	LOGD("renderTextureStartX=%f renderTextureEndX=%f renderTextureStartY=%f renderTextureEndY=%f",
	//		 renderTextureStartX, renderTextureEndX, renderTextureStartY, renderTextureEndY);

//	LOGD("CGuiViewMovingPaneImage::RenderImGui: image=%x", image);
	
	if (image)
	{
		if (UpdateImageData())
		{
			image->ReBindImage();
		}

		if (image->isBound)
		{
			if (shader)
			{
				shader->UseShaderProgram();
			}
			
			BlitQuarterTurns(image, renderMapPosX, renderMapPosY, -1, renderMapSizeX, renderMapSizeY,
							 renderTextureStartX,
							 renderTextureStartY,
							 renderTextureEndX,
							 renderTextureEndY,
							 rotationQuarters);
			
			if (shader)
			{
				shader->ResetState();
			}
		}
	}
	
	RenderMovingPane();

//	VID_ResetClipping();
	
	//	// debug cursor
	//	float px = cursorX * sizeX + posX;
	//	float py = cursorY * sizeY + posY;
	//	BlitPlus(px, py, posZ, 15, 15, 1, 0, 0, 1);

	PostRenderImGui();
}

void CGuiViewMovingPaneImage::ScreenPosToImagePos(float screenX, float screenY, int *imageX, int *imageY)
{
	ScreenPosToPanePos(screenX, screenY, imageX, imageY);
}

void CGuiViewMovingPaneImage::SetShader(CRenderShader *shader)
{
	this->shader = shader;
}
