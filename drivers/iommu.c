/* The answer of a platform that does not implement iommu_translation() (include/iommu.h): nothing can tell, so
 * drivers that depend on the answer stay away from their device. A platform's own definition replaces this
 * one. */
#include "iommu.h"

__attribute__((weak)) enum iommu_state iommu_translation(unsigned segment, uint8_t bus, uint8_t devfn)
{
    return IOMMU_UNKNOWN;
}
