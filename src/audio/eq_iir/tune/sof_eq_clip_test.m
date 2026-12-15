function r = sof_eq_clip_test(iir_txt, fir_txt, x, fs, name, quiet)

% SOF_EQ_CLIP_TEST  Peak levels of a test signal through SOF IIR + FIR EQ
%
%   R = SOF_EQ_CLIP_TEST(IIR_TXT, FIR_TXT, X, FS, NAME, QUIET)
%
%   IIR_TXT  sof-ctl text blob of the IIR EQ, '' to skip
%   FIR_TXT  sof-ctl text blob of the FIR EQ, '' to skip
%   X        test signal, column vector, full scale is +/- 1.0
%   FS       sample rate in Hz, only for the report
%   NAME     signal name for the report
%
%   The firmware IIR (src/math/iir_df2t_generic.c) saturates to Q1.31 at
%   each biquad output before the gain, and again after the section shift
%   and Q2.14 gain. The 64 bit delay lines do not saturate. The FIR
%   saturates its output. This model runs the quantized coefficients in
%   double precision without saturation and reports the peak level at
%   each saturation point in dBFS. A positive value is the amount of
%   clipping, a negative value is the margin. The response assigned to
%   the first channel is used, a bypass assignment passes the signal
%   through. Parallel IIR branches are summed as in the firmware, each
%   running sum after a branch addition is also a saturation point.
%
%   R.points  names of the saturation points
%   R.peak_db peak level at each point in dBFS
%   R.margin_db  smallest margin over all points, negative if clipping

% SPDX-License-Identifier: BSD-3-Clause
%
% Copyright (c) 2026, Intel Corporation.

if nargin < 5, name = 'signal'; end
x = x(:);
pts = {};
pk = [];
y = x;

if ~isempty(iir_txt)
	if ischar(iir_txt)
		[sec, nser] = iir_sections(iir_txt);
	else
		sec = iir_txt;	% section matrix in the blob format, in series
		nser = size(sec, 1);
	end
	nbr = 0;
	if nser > 0
		nbr = size(sec, 1) / nser;
	end
	x_iir = y;
	if nbr > 0
		y = zeros(size(x_iir));
	end
	for j = 1:nbr
		t = x_iir;
		for k = 1:nser
			i = (j - 1) * nser + k;
			% Q2.30 coefficients, the blob stores -a1 and -a2
			a = [1, -sec(i,2) / 2^30, -sec(i,1) / 2^30];
			b = [sec(i,5), sec(i,4), sec(i,3)] / 2^30;
			shift = sec(i,6);
			gain = sec(i,7) / 2^14;
			t = filter(b, a, t);
			pts{end+1} = sprintf('IIR section %d output', i);
			pk(end+1) = peak_db(t);
			t = t * gain * 2^(-shift);
			if gain ~= 1 || shift ~= 0
				pts{end+1} = sprintf('IIR section %d after gain %.3f shift %d', ...
						     i, gain, shift);
				pk(end+1) = peak_db(t);
			end
		end
		% The firmware saturates the sum after each branch addition
		y = y + t;
		if j > 1
			pts{end+1} = sprintf('IIR sum of parallel branches 1 - %d', j);
			pk(end+1) = peak_db(y);
		end
	end
end

if ~isempty(fir_txt)
	fb = dlmread(fir_txt);
	fh = sof_eq_fir_blob_decode(fb(:), []);
	fe = sof_eq_fir_blob_decode(fb(:), fh.assign_response(1));
	y = filter(fe.b, 1, y);
	pts{end+1} = 'FIR output';
	pk(end+1) = peak_db(y);
end

r.name = name;
r.points = pts;
r.peak_db = pk;
r.margin_db = -max([pk, peak_db(y)]);
r.in_peak_db = peak_db(x);
r.in_rms_db = 20 * log10(sqrt(mean(x .^ 2)));
r.out_rms_db = 20 * log10(sqrt(mean(y .^ 2)));

if nargin < 6 || ~quiet
printf('\n%s: input peak %.1f dBFS, RMS %.1f dBFS, output RMS %.1f dBFS\n', ...
       name, r.in_peak_db, r.in_rms_db, r.out_rms_db);
for i = 1:numel(pts)
	if pk(i) > 0
		s = sprintf('CLIPS by %.1f dB', pk(i));
	else
		s = sprintf('margin %.1f dB', -pk(i));
	end
	printf('  %-40s peak %+6.1f dBFS  %s\n', pts{i}, pk(i), s);
end
end
end

function [sec, nser] = iir_sections(fn)
% Parse the sof-ctl text blob: 2 words control header, 8 words ABI header,
% then size, channels, responses, 4 reserved, assign_response[channels],
% and per response: num_sections, num_sections_in_series, 4 reserved,
% sections of {a2, a1, b2, b1, b0, shift, gain}. Return the sections of
% the response assigned to the first channel, empty for bypass.
w = dlmread(fn);
w = w(:)';
w(w > 2^31 - 1) = w(w > 2^31 - 1) - 2^32;
nch = w(12);
nresp = w(13);
resp = w(18);
sec = zeros(0, 7);
nser = 0;
if resp < 0
	return
end
if resp >= nresp
	error('assign_response %d exceeds %d responses', resp, nresp);
end
p = 18 + nch;
for r = 0:resp
	nsec = w(p);
	nser = w(p + 1);
	if r < resp
		p = p + 6 + 7 * nsec;
	end
end
if nsec > 0 && (nser < 1 || nser > nsec || mod(nsec, nser))
	error('Invalid num_sections %d, num_sections_in_series %d', nsec, nser);
end
p = p + 6;
sec = reshape(w(p:p + 7 * nsec - 1), 7, nsec)';
end

function d = peak_db(x)
d = 20 * log10(max(abs(x)) + 1e-20);
end
