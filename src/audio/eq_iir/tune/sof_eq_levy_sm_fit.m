function [z, p, k, info] = sof_eq_levy_sm_fit(f, d_db, fs, opt)

% SOF_EQ_LEVY_SM_FIT  Fit an IIR EQ with Levy and Steiglitz-McBride
%
%   [Z, P, K, INFO] = SOF_EQ_LEVY_SM_FIT(F, D_DB, FS, OPT)
%
%   F     Frequency grid in Hz (log spaced).
%   D_DB  Desired EQ magnitude in dB (target minus measurement) on F.
%   FS    Sample rate in Hz.
%   OPT   Struct with fields:
%           n_bq       number of biquads to fit, order 2 * n_bq
%           fixed      fixed peq rows, e.g. [PEQ_HP2 80 0 0], their
%                      response is removed from the target
%           fmin, fmax fit band in Hz, weight 1
%           f_lo, f_hi soft band edges in Hz, weight w_edge outside
%                      [fmin, fmax] up to these, 0 beyond
%           noct       fractional octave smoothing of D_DB, e.g. 1/3
%           max_boost  limit in dB of the desired boost relative to the
%                      500 Hz - 5 kHz median level
%           dip_db     limit in dB of narrow boosts above the 1 octave
%                      smoothed desired response, Inf to disable
%           lambda     frequency warping coefficient, 0 for none. About
%                      0.75 at 48 kHz approximates the Bark scale.
%           iter       number of Steiglitz-McBride iterations after the
%                      Levy equation error fit
%           nfft       uniform frequency grid size for the fit
%
%   Z, P, K  zeros, poles and gain of the fitted filter without the fixed
%            rows, overall level free
%
%   INFO  Struct with the smoothed and limited desired response d_s, the
%         upper limit d_max of the desired response from max_boost and
%         dip_db, and the response of the fixed rows h_fixed on F. A
%         following FIR can use d_max to not restore the limited boosts.
%
%   Classic method: the magnitude target is made minimum phase with the
%   real cepstrum, optionally on a frequency warped axis, then fitted by
%   the weighted equation error method of Levy and refined by
%   Steiglitz-McBride iterations that re-weight the equation error
%   with 1/|A|^2 of the previous iteration. Without the iterations the
%   equation error fit is poor. Unstable poles are reflected inside the
%   unit circle. The warped filter is mapped back by substituting the
%   allpass for the unit delay.
%
%   The weighted fit is implemented here since invfreqz() of the Octave
%   signal package 1.4.7 does not apply the weights in its default least
%   squares method and has no Steiglitz-McBride iterations.

% SPDX-License-Identifier: BSD-3-Clause
%
% Copyright (c) 2026, Intel Corporation.

f = f(:); d_db = d_db(:);
valid = isfinite(d_db);

%% Target as in the greedy fit: smoothing, boost limit, narrow boost limit
d_s = smooth_noct(f, d_db, opt.noct, valid);
jm = valid & f >= 500 & f <= 5000;
ref = median(d_s(jm));
d_max = (ref + opt.max_boost) * ones(size(f));
d_s(valid) = min(d_s(valid), d_max(valid));
if isfinite(opt.dip_db)
	d_1 = smooth_noct(f, d_s, 1, valid);
	d_max(valid) = min(d_max(valid), d_1(valid) + opt.dip_db);
	d_s(valid) = min(d_s(valid), d_max(valid));
end
h_fixed = zeros(size(f));
for i = 1:size(opt.fixed, 1)
	h_fixed = h_fixed + row_db(opt.fixed(i,:), f, fs);
end
d_fit = d_s - h_fixed;

%% Uniform grid in the (warped) frequency domain, nu in 0..pi. The
%  original frequency of each grid point is from the inverse warping.
n = opt.nfft;
nu = linspace(0, pi, n)';
lam = opt.lambda;
w = nu - 2 * atan(lam * sin(nu) ./ (1 + lam * cos(nu)));
fw = w * fs / (2 * pi);

% Target and weights at the grid, flat extension outside the fit band
lf = log(f(valid)); dv = d_fit(valid);
fq = min(max(fw, opt.f_lo), opt.f_hi);
m_db = interp1(lf, dv, log(max(fq, f(find(valid, 1)))), 'linear', 'extrap');
wt = zeros(n, 1);
wt(fw >= opt.f_lo & fw <= opt.f_hi) = opt.w_edge;
wt(fw >= opt.fmin & fw <= opt.fmax) = 1;
if lam == 0
	% Equal weight per octave on the linear axis
	wt = wt ./ max(fw, opt.f_lo);
	wt = wt / max(wt);
end

%% Minimum phase from the real cepstrum
H = minphase(m_db);

%% Levy fit, then Steiglitz-McBride re-weighting
nb = 2 * opt.n_bq;
[B, A] = levy_fit(H, nu, nb, nb, wt);
A = polystab_local(A);
for it = 1:opt.iter
	ea = abs(polyval(fliplr(A), exp(-1i * nu)));
	[B, A] = levy_fit(H, nu, nb, nb, wt ./ max(ea, 1e-6) .^ 2);
	A = polystab_local(A);
end

%% Map back from the warped domain, z~^-1 = (z^-1 - lam) / (1 - lam z^-1)
if lam ~= 0
	B = dewarp(B, lam);
	A = dewarp(A, lam);
	B = B / A(1); A = A / A(1);
end
[z, p, k] = tf2zp(B, A);

info.d_s = d_s;
info.d_max = d_max;
info.h_fixed = h_fixed;
end

function [B, A] = levy_fit(H, w, nb, na, wt)
% Weighted equation error fit (Levy), minimizes
% sum wt |B(e^jw) - H A(e^jw)|^2 with a0 = 1. Octave invfreqz() is not
% used since its default least squares method ignores the weights.
zk = exp(-1i * w(:));
M = [zk .^ (0:nb), -H(:) .* zk .^ (1:na)];
sw = sqrt(wt(:));
M = M .* sw;
r = H(:) .* sw;
x = [real(M); imag(M)] \ [real(r); imag(r)];
B = x(1:nb+1).';
A = [1, x(nb+2:end).'];
end

function H = minphase(m_db)
% Minimum phase response with the magnitude m_db on a 0..pi grid
n = numel(m_db);
lm = log(10 .^ (m_db / 20));
full = [lm; lm(end-1:-1:2)];
c = real(ifft(full));
N = numel(full);
fold = zeros(N, 1);
fold(1) = c(1);
fold(2:N/2) = 2 * c(2:N/2);
fold(N/2+1) = c(N/2+1);
Hf = exp(fft(fold));
H = Hf(1:n);
end

function a = polystab_local(a)
r = roots(a);
k = abs(r) > 1;
r(k) = 1 ./ conj(r(k));
a = a(1) * real(poly(r));
end

function q = dewarp(c, lam)
% Substitute z^-1 -> (z^-1 - lam) / (1 - lam z^-1) in sum c(k+1) z^-k,
% common denominator (1 - lam z^-1)^n dropped, it cancels in B / A
n = numel(c) - 1;
q = zeros(1, n + 1);
for kk = 0:n
	t = 1;
	for i = 1:kk, t = conv(t, [-lam 1]); end
	for i = 1:n-kk, t = conv(t, [1 -lam]); end
	q = q + c(kk + 1) * t;
end
end

function h = row_db(row, f, fs)
[z, p, k] = sof_eq_define_parametric_eq(row, fs);
zz = exp(1i * 2 * pi * f / fs);
num = k * ones(size(zz));
for i = 1:numel(z), num = num .* (zz - z(i)); end
den = ones(size(zz));
for i = 1:numel(p), den = den .* (zz - p(i)); end
h = 20 * log10(abs(num ./ den) + 1e-12);
end

function y = smooth_noct(f, x, noct, valid)
lf = log2(f);
y = zeros(size(x));
for i = 1:numel(f)
	if ~valid(i), continue; end
	j = abs(lf - lf(i)) <= noct / 2 & valid;
	y(i) = mean(x(j));
end
end
