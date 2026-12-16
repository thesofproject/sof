function iir_resp = sof_eq_iir_blob_quant(eq_z, eq_p, eq_k, opt)

%% Convert IIR coefficients to 2nd order sections and quantize
%
%  iir_resp = sof_eq_iir_blob_quant(z, p, k)
%  iir_resp = sof_eq_iir_blob_quant(z, p, k, opt)
%
%  z - zeros
%  p - poles
%  k - gain
%  opt - optional struct for the biquads scaling
%        opt.scaling = 'sine' (default) scales each biquad alone to -6 dB
%                      peak gain.
%        opt.scaling = 'program_noise' scales each biquad so that the
%                      IEC 60268-1 simulated programme signal at 0 dBFS
%                      peak has its peak opt.margin_db below full scale
%                      at the biquad output, with the preceding biquads
%                      included.
%        opt.margin_db  - margin in dB, default 1
%        opt.fs         - sample rate in Hz, default 48000
%        opt.crest      - programme signal crest factor, default 2
%        opt.t          - programme signal length in s, default 60
%
%  iir_resp - vector to setup an IIR equalizer with number of sections, shifts,
%  and quantized coefficients
%

%%
% Copyright (c) 2016, Intel Corporation
% All rights reserved.
%
% Redistribution and use in source and binary forms, with or without
% modification, are permitted provided that the following conditions are met:
%   * Redistributions of source code must retain the above copyright
%     notice, this list of conditions and the following disclaimer.
%   * Redistributions in binary form must reproduce the above copyright
%     notice, this list of conditions and the following disclaimer in the
%     documentation and/or other materials provided with the distribution.
%   * Neither the name of the Intel Corporation nor the
%     names of its contributors may be used to endorse or promote products
%     derived from this software without specific prior written permission.
%
% THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
% AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
% IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
% ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
% LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
% CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
% SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
% INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
% CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
% ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
% POSSIBILITY OF SUCH DAMAGE.
%
% Author: Seppo Ingalsuo <seppo.ingalsuo@linux.intel.com>
%

%% Settings
bits_iir = 32; % Q2.30
qf_iir = 30;
bits_gain = 16; % Q2.14
qf_gain = 14;
scale_max = -6; % dB, scale biquads peak gain to this

if nargin < 4
	opt = struct();
end
if ~isfield(opt, 'scaling'), opt.scaling = 'sine'; end
if ~isfield(opt, 'margin_db'), opt.margin_db = 1; end
if ~isfield(opt, 'fs'), opt.fs = 48000; end
if ~isfield(opt, 'crest'), opt.crest = 2; end
if ~isfield(opt, 't'), opt.t = 60; end
switch opt.scaling
case 'sine'
case 'program_noise'
	y_psn = sof_iec60268_program_noise(opt.fs, opt.t, opt.crest, 1);
	target_psn = 10^(-opt.margin_db / 20);
otherwise
	error('Unknown biquads scaling %s', opt.scaling);
end
b_max = 2 - 2^(1 - qf_iir); % Largest Q2.30 coefficient
plot_pz = 0;
plot_fr = 0;

%% Convert IIR to 2nd order sections
%  This a simple implementation of zp2sos() function. It is not used here due
%  to utilization of rather strong scaling and resulting low SNR with the
%  available word length in EQ in SOF. This poles and zeros allocation to
%  biquads is base only in ascending sort of angular frequency. The roots
%  are grouped first into complex conjugate pairs and pairs of real roots
%  so that every biquad has real coefficients.
nb = ceil(max(length(eq_z), length(eq_p)) / 2);
eq_z = pair_roots(eq_z, 2 * nb);
eq_p = pair_roots(eq_p, 2 * nb);
sos = zeros(nb, 6);
for i = 1:nb
        j = 2*(i-1)+1;
        if i == 1
                [b, a] = zp2tf(eq_z(j:j+1), eq_p(j:j+1), eq_k);
        else
                [b, a] = zp2tf(eq_z(j:j+1), eq_p(j:j+1), 1);
        end
        sos(i,1:3) = real(b);
        sos(i,4:6) = real(a);
end
gain = 1;

%% Convert 2nd order sections to SOF parameters format and scale the biquads
%  with criteria below (Gain max -6 dB at any frequency). Then calculate
%  scaling shifts and finally gain multiplier for output.
sz = size(sos);
nbr_sections = sz(1);
n_section_header = 6; % Two plus reserved[4] in ABI
n_section = 7;
iir_resp = int32(zeros(1,n_section_header+nbr_sections*n_section));
iir_resp(1) = nbr_sections;
iir_resp(2) = nbr_sections; % Note: All sections in series

scale_max_lin = 10^(scale_max/20);
for n=1:nbr_sections
        b = sos(n,1:3);
        a = sos(n,4:6);
        if plot_pz
                figure
                zplane(b,a);
                tstr = sprintf('SOS %d poles and zeros', n);
                title(tstr);
        end

        if strcmp(opt.scaling, 'program_noise')
                % Peak at this biquad output with the scaled preceding
                % biquads, limited by the Q2.30 range of b
                scale = target_psn / max(abs(filter(b, a, y_psn)));
                scale = min(scale, b_max / max(abs(b)));
                y_psn = filter(b * scale, a, y_psn);
        else
                np = 1024;
                [h, w] = freqz(b, a, np);
                hm = max(abs(h));
                scale = scale_max_lin/hm;
        end
        gain_remain = 1/scale;
        gain = gain*gain_remain;
        b = b * scale;
        ma = max(abs(a));
        mb = max(abs(b));
        if plot_fr
                figure
                [h, w] = freqz(b, a, np);
                plot(w, 20*log10(abs(h))); grid on;
                xlabel('Frequency (w)');
                ylabel('Magnitude (dB)');
                tstr = sprintf('SOS %d frequency response', n);
                title(tstr);
        end

        %% Apply remaining gain at last section output
        if n == nbr_sections
                section_shift = -fix(log(gain)/log(2));
                section_gain= gain/2^(-section_shift);
        else
                section_shift = 0;
                section_gain = 1;
        end

        %% Note: Invert sign of a!
        %% Note:  a(1) is omitted, it's always 1
        m = n_section_header+(n-1)*n_section+1;
        iir_resp(m:m+1) = sof_eq_coef_quant(-a(3:-1:2), bits_iir, qf_iir);
        iir_resp(m+2:m+4) =  sof_eq_coef_quant( b(3:-1:1), bits_iir, qf_iir);
        iir_resp(m+5) = section_shift;
        iir_resp(m+6) = sof_eq_coef_quant( section_gain, bits_gain, qf_gain);

	%fprintf('sec=%d, shift=%d, gain=%f\n', n, section_shift, section_gain);

end

end

function r = pair_roots(r, n)
% Order the roots for the biquads, padded with roots at origin to length n.
% Complex roots are taken as conjugate pairs, the real roots in pairs of
% two in ascending order of angle. The pairs are then sorted by ascending
% angular frequency.
r = r(:);
r = [r; zeros(n - numel(r), 1)];
is_real = abs(imag(r)) <= 1e-9 * max(1, abs(r));
rr = real(r(is_real));
rc = r(~is_real);
cp = rc(imag(rc) > 0);
cn = rc(imag(rc) < 0);
if numel(cp) ~= numel(cn)
	error('Complex roots are not in conjugate pairs');
end
pairs = zeros(0, 2);
keys = [];
for i = 1:numel(cp)
	[d, j] = min(abs(cn - conj(cp(i))));
	if d > 1e-6 * max(1, abs(cp(i)))
		error('No complex conjugate found for root %s', num2str(cp(i)));
	end
	cn(j) = [];
	pairs(end + 1, :) = [cp(i), conj(cp(i))];
	keys(end + 1) = abs(angle(cp(i)));
end
[~, i] = sort(abs(angle(rr)));
rr = rr(i);
for i = 1:2:numel(rr)
	pairs(end + 1, :) = [rr(i), rr(i + 1)];
	keys(end + 1) = mean(abs(angle(rr(i:i + 1))));
end
[~, i] = sort(keys);
pairs = pairs(i, :);
r = reshape(pairs.', [], 1);
end
