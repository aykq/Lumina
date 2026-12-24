void Renderer::UploadMapTileRaw(int, int, int, const uint8_t*, UINT, UINT) {}
void Renderer::LoadAnimationFrames(const std::vector<AnimFrame>&) {}
void Renderer::ClearAnimation() {}
static int g_frameMs = 100, g_framesAdvanced = 0;
int  Renderer::AdvanceFrame() { ++g_framesAdvanced; return g_frameMs; }
int  Renderer::GetCurrentFrameDuration() const { return 100; }
void Renderer::LoadThumbnail(const std::wstring&, const uint8_t*, UINT, UINT) {}
bool Renderer::HasThumbnail(const std::wstring&) const { return false; }
bool Renderer::ShowThumbnailAsPlaceholder(const std::wstring&) { return false; }
void Renderer::SetStripSlots(const std::vector<std::wstring>&, int) {}
int  Renderer::GetThumbClickOffset(float, float) const { return 0; }
