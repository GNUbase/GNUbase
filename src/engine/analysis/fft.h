// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>
#include <complex>
#include <cstddef>
#include <vector>

namespace gnubase::engine::analysis
{
	// An iterative radix-2 FFT in place; the size is a power of two.
	class Fft
	{
	public:
		explicit Fft(size_t size) : m_twiddles(size / 2)
		{
			constexpr double pi = 3.14159265358979323846;
			for (size_t k = 0; k < m_twiddles.size(); ++k)
				m_twiddles[k] = std::polar(1.0, -2.0 * pi * static_cast<double>(k) / static_cast<double>(size));
		}

		void transform(std::vector<std::complex<double>>& data) const
		{
			const size_t size = data.size();
			for (size_t i = 1, j = 0; i < size; ++i)
			{
				size_t bit = size >> 1;
				for (; (j & bit) != 0; bit >>= 1)
					j ^= bit;
				j ^= bit;
				if (i < j)
					std::swap(data[i], data[j]);
			}
			for (size_t length = 2; length <= size; length <<= 1)
			{
				const size_t half = length / 2;
				const size_t stride = size / length;
				for (size_t start = 0; start < size; start += length)
				{
					for (size_t k = 0; k < half; ++k)
					{
						const std::complex<double> even = data[start + k];
						const std::complex<double> odd = data[start + k + half] * m_twiddles[k * stride];
						data[start + k] = even + odd;
						data[start + k + half] = even - odd;
					}
				}
			}
		}

	private:
		std::vector<std::complex<double>> m_twiddles;
	};
}
