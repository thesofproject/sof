function [x, info] = sof_iec60268_program_noise(fs, t, crest, seed)

% SOF_IEC60268_PROGRAM_NOISE  Simulated programme signal (IEC 60268-1)
%
%   [X, INFO] = SOF_IEC60268_PROGRAM_NOISE(FS, T, CREST, SEED)
%
%   FS     Sample rate in Hz, default 48000.
%   T      Length in seconds, default 30.
%   CREST  Target crest factor, peak / RMS as a linear ratio, default 2.0.
%          The EN 50332-1 use of the signal limits the crest factor to
%          1.8 - 2.2. Use 0 to skip the crest factor limiting (Gaussian
%          noise, crest factor about 4 - 5).
%   SEED   Random generator seed for the phases, default 1.
%
%   X      Column vector, scaled to a peak of 1.0 (0 dBFS).
%   INFO   Struct with the achieved crest factor and the 1/3 octave band
%          levels of X against the specification.
%
%   The spectrum is set in the frequency domain from the 1/3 octave band
%   levels of the IEC 60268-1 simulated programme signal (pink noise
%   shaped to the average spectrum of speech and music, 20 Hz - 20 kHz,
%   flat 250 - 800 Hz). The levels are interpolated on a log frequency
%   axis and divided by frequency to get the power per FFT bin. The
%   spectrum extends to the outer edges of the 20 Hz and 20 kHz bands,
%   or to FS / 2, with the levels extrapolated from the edge bands. The
%   phases are random. The crest factor is reduced by iterative clipping
%   with re-imposing of the magnitude spectrum after each clip.
%
%   The band levels are from the SoundExpert test signal page
%   (https://soundexpert.org/test-signals) that lists the IEC 60268-1
%   values. Check them against the standard before a compliance use.

% SPDX-License-Identifier: BSD-3-Clause
%
% Copyright (c) 2026, Intel Corporation.

if nargin < 1 || isempty(fs), fs = 48000; end
if nargin < 2 || isempty(t), t = 30; end
if nargin < 3 || isempty(crest), crest = 2.0; end
if nargin < 4 || isempty(seed), seed = 1; end

%% IEC 60268-1 simulated programme signal, 1/3 octave band levels in dB
fb = [20 25 31.5 40 50 63 80 100 125 160 200 250 315 400 500 630 800 ...
      1000 1250 1600 2000 2500 3150 4000 5000 6300 8000 10000 12500 ...
      16000 20000];
ab = [-13.4 -10.2 -7.4 -5.2 -3.5 -2.3 -1.4 -0.9 -0.5 -0.2 -0.1 0 0 0 0 ...
      0 0 -0.1 -0.3 -0.6 -1 -1.6 -2.5 -3.7 -5.1 -7 -9.4 -11.9 -14.8 ...
      -18.2 -21.6];

%% Magnitude per FFT bin, power per bin = band power / bandwidth ~ 1/f
n = round(t * fs);
n = n + mod(n, 2);
f = (0:n/2)' * fs / n;
k = f >= fb(1) * 2^(-1/6) & f < min(fb(end) * 2^(1/6), fs / 2);
a_db = -inf(size(f));
a_db(k) = interp1(log(fb), ab, log(f(k)), 'linear', 'extrap');
mag = zeros(size(f));
mag(k) = sqrt(10 .^ (a_db(k) / 10) ./ f(k));

%% Random phase noise
rand('seed', seed);
ph = 2 * pi * rand(size(f));
x = spec_to_time(mag .* exp(1i * ph), n);

%% Crest factor limiting: clip, re-impose the magnitude, repeat
if crest > 0
	for iter = 1:100
		lim = crest * rms(x);
		x = min(max(x, -lim), lim);
		X = fft(x);
		X = X(1:n/2+1);
		x = spec_to_time(mag .* exp(1i * angle(X)), n);
		if max(abs(x)) / rms(x) <= crest * 1.01
			break;
		end
	end
	% Final clip at the target, a small spectral error remains
	lim = crest * rms(x);
	x = min(max(x, -lim), lim);
end

x = x / max(abs(x));
info.crest = max(abs(x)) / rms(x);
info.rms_dbfs = 20 * log10(rms(x));

%% Check: 1/3 octave band levels of the result relative to 500 Hz band
X = abs(fft(x)) .^ 2;
X = X(1:n/2+1);
lev = zeros(size(fb));
for i = 1:numel(fb)
	j = f >= fb(i) * 2^(-1/6) & f < fb(i) * 2^(1/6);
	lev(i) = 10 * log10(sum(X(j)) + eps);
end
lev = lev - lev(fb == 500);
info.fb = fb;
info.spec_db = ab;
info.band_db = lev;
end

function x = spec_to_time(Xh, n)
X = [Xh; conj(Xh(end-1:-1:2))];
x = real(ifft(X));
x = x / rms(x);
end

function y = rms(x)
y = sqrt(mean(x .^ 2));
end
