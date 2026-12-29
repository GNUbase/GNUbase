# Built-in HRTF set

Derived from the SADIE II Database (KU100 subject, 48 kHz, 24-bit, 256-tap HRIRs).

Copyright 2018, The University of York. Developed at The Audio Lab, Department of Electronic
Engineering, University of York, UK by Cal Armstrong, Lewis Thresh and Gavin Kearney as part of
the SADIE Project.
https://www.york.ac.uk/sadie-project/database.html

Licensed under the Apache License, Version 2.0; see LICENSE.txt.

The original dataset must be referenced whenever used in original or modified form:
C. Armstrong, L. Thresh and G. Kearney, "A Perceptual Evaluation of Individual and
Non-Individual HRTFs: A Case Study of the SADIE II Database", Applied Sciences 8(11), 2029,
https://doi.org/10.3390/app8112029

The file contains filters derived from the measurements for the 26-point Lebedev grid:
first- to fourth-order AmbiX (ACN/SN3D) binaural decoding filters with max-rE weights, one left
and one right ear for each Ambisonics component, 256 taps at 48 kHz, normalized to an average
power of 1 over the sphere, stored as float32 little-endian values after a 20-byte header:
"GBHRTF01", then uint32 little-endian 48000 (sample rate), 256 (taps), 2 (ears) and 4 (orders),
then the filters of orders 1 to 4, each as [ear][component][tap].
