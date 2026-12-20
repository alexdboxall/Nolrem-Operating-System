
void KeInitCsprng(void);
uint32_t KeNextCsprng(void);
void KeCsprngAddEntropy(const void* data, size_t len);
void KeAddIrqTimeAsCsprngEntropy(void);
