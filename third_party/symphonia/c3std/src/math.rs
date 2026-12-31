//! The floating-point methods `std` adds to `f32` and `f64`, as traits over `libm`.

macro_rules! float_ext {
    ($name:ident, $float:ty, $pow:ident, $sincos:ident, $($method:ident = $function:ident),*) => {
        pub trait $name: Sized {
            $(fn $method(self) -> Self;)*
            fn powf(self, n: Self) -> Self;
            fn powi(self, n: i32) -> Self;
            fn sin_cos(self) -> (Self, Self);
        }

        impl $name for $float {
            $(#[inline]
            fn $method(self) -> Self {
                libm::$function(self)
            })*
            #[inline]
            fn powf(self, n: Self) -> Self {
                libm::$pow(self, n)
            }
            #[inline]
            fn powi(self, n: i32) -> Self {
                libm::$pow(self, n as $float)
            }
            #[inline]
            fn sin_cos(self) -> (Self, Self) {
                libm::$sincos(self)
            }
        }
    };
}

float_ext!(F32Ext, f32, powf, sincosf, sin = sinf, cos = cosf, tan = tanf, atan = atanf, sqrt = sqrtf, exp = expf,
    ln = logf, log2 = log2f, log10 = log10f, floor = floorf, ceil = ceilf, round = roundf, trunc = truncf);
float_ext!(F64Ext, f64, pow, sincos, sin = sin, cos = cos, tan = tan, atan = atan, sqrt = sqrt, exp = exp,
    ln = log, log2 = log2, log10 = log10, floor = floor, ceil = ceil, round = round, trunc = trunc);
