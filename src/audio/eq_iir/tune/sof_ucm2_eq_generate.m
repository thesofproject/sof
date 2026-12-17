function sof_ucm2_eq_generate(sys_vendor, product_name, endpoint, meas_file, iir_opt)

% SOF_UCM2_EQ_GENERATE  Fit IIR + FIR endpoint EQ from a measurement.
%
%   sof_ucm2_eq_generate(SYS_VENDOR, PRODUCT_NAME, ENDPOINT, MEAS_FILE)
%   sof_ucm2_eq_generate(SYS_VENDOR, PRODUCT_NAME, ENDPOINT, MEAS_FILE, IIR_OPT)
%
%   SYS_VENDOR   DMI /sys/devices/virtual/dmi/id/sys_vendor value, e.g.
%                'Acme Ltd.'. Kept verbatim (with spaces and case) for the
%                product_configs directory name.
%   PRODUCT_NAME DMI product_name value, e.g. 'Model 100'. Kept
%                verbatim for the .conf file name.
%   ENDPOINT     Endpoint being tuned, e.g. 'speaker' or 'headphone'. Used
%                lower case in blob file names and capitalized in the
%                Define.PostMixerAnalogPlayback<Endpoint>... (HDA) and
%                Define.PostMixer<Endpoint>Playback... (SoundWire) UCM
%                keys. Both are written so the file suits either type.
%   MEAS_FILE    Path to a comma separated numbers text file whose first
%                column is the measurement frequency in Hz and whose
%                remaining columns are one or more measured magnitude
%                traces in dB. Multiple traces are averaged.
%                Such a file can be produced with sof_mls_freq_resp.m.
%                Excel workbooks (.xls, .xlsx, .xlsm) and OpenDocument
%                spreadsheets (.ods) are also accepted; the format is
%                detected from the file extension and imported via
%                xlsread from the Octave 'io' package. The workbook
%                is expected to contain the same [freq, resp...] numeric
%                layout with no header row, matching
%                sof_ucm2_eq_example.xlsx.
%
%                A cell array of paths is also accepted, e.g.
%                { 'mls-a.txt', 'mls-b.txt', 'mls-c.txt' }. Each file is
%                loaded independently (per-file column averaging still
%                applies) and the per-file magnitudes are then averaged
%                together. All files must share the same frequency
%                grid; a mismatch raises an error.
%
%   IIR_OPT      Optional struct to override the IIR fit options of
%                design_iir_levy_sm(), e.g. struct('n_bq', 4) for one
%                more biquad. See sof_eq_levy_sm_fit.m for the fields.
%
%   The IIR is a fixed HP2 at 80 Hz and IIR_OPT.n_bq (default 3) biquads
%   fitted to the desired response with the classic Levy equation error
%   method and Steiglitz-McBride iterations on a frequency warped axis,
%   see sof_eq_levy_sm_fit.m. A short minimum phase FIR corrects the
%   residual in the mid band, a linear phase FIR is used if the minimum
%   phase design deviates more from the target. The IIR and
%   FIR levels and the IIR biquads scaling are set with the IEC 60268-1
%   simulated programme signal so that a 0 dBFS peak signal does not clip
%   in the EQ, with eq.norm_program_noise_margin_db margin. The output
%   level is lower than with a loudness normalization, a DRC after the
%   EQ is expected to restore it. At the end the quantized blobs are
%   checked with an independent programme signal.
%
%   The binary IIR and FIR blobs consumed by UCM are written to
%     ./ucm2_blobs_sof/ipc4/eq_iir/<endpoint>_<vendor>_<product>_iir.bin
%     ./ucm2_blobs_sof/ipc4/eq_fir/<endpoint>_<vendor>_<product>_fir.bin
%
%   The matching sof-ctl text dumps for manual testing are written under
%   the SOF source tree (independent of the caller's current directory):
%     <sof>/tools/ctl/ipc4/eq_iir/<endpoint>_<vendor>_<product>_iir.txt
%     <sof>/tools/ctl/ipc4/eq_fir/<endpoint>_<vendor>_<product>_fir.txt
%
%   and a UCM include file that will be picked up automatically by UCM is
%   written to
%     ./ucm2_blobs_sof/product_configs/<SYS_VENDOR>/<PRODUCT_NAME>.conf
%
%   Run this to see a design example and produced configuration for ALSA UCMv2
%     sof_ucm2_eq_generate('example', 'example', 'speaker', 'sof_ucm2_eq_example.txt');
%   or
%     sof_ucm2_eq_generate('example', 'example', 'speaker', 'sof_ucm2_eq_example.xlsx');

% SPDX-License-Identifier: BSD-3-Clause
%
% Copyright (c) 2026, Intel Corporation.

if nargin < 5
	iir_opt = struct();
end
if nargin < 4
	help sof_ucm2_eq_generate
	printf('\n');
	error('Usage: sof_ucm2_eq_generate(sys_vendor, product_name, endpoint, meas_file)');
end

%% Validate DMI and endpoint inputs before they are used to build any
%% path or UCM key. sys_vendor and product_name are kept verbatim as
%% directory / file name components under product_configs/, so they must
%% not contain path separators or traversal segments. endpoint is
%% capitalized and dropped into Define.PostMixer<Endpoint>Playback...
%% keys, so it has to be a plain letter identifier.
validate_dmi_field('sys_vendor', sys_vendor);
validate_dmi_field('product_name', product_name);
validate_endpoint(endpoint);

%% Load the signal package up front so the script fails cleanly on a
%% system missing it, before any output directories are created. The io
%% package is only pulled in when the measurement file is a spreadsheet
%% (see load_measurement below), so text-only users do not need it.
pkg load signal;

%% Derive blob base name and output paths from the DMI info + endpoint.
%% The binary blobs go into a UCM-shaped staging tree (ucm2_blobs_sof/)
%% that mirrors the alsa-ucm-conf layout. The sof-ctl text dumps go into
%% the regular tools/ctl/ipc4/eq_{iir,fir}/ locations so they can be used
%% for manual testing with sof-ctl the same way as the other tune scripts;
%% UCM itself does not consume these .txt files. The tools/ctl path is
%% derived from the location of this script so it works regardless of the
%% caller's current directory.
endpoint_lc = lower(endpoint);
base = sprintf('%s_%s_%s', endpoint_lc, ...
               sanitize_name('sys_vendor', sys_vendor), ...
               sanitize_name('product_name', product_name));
out_root = 'ucm2_blobs_sof';
cpath4 = fullfile(out_root, 'ipc4');
iir_bin = fullfile('eq_iir', [base '_iir.bin']);
fir_bin = fullfile('eq_fir', [base '_fir.bin']);
conf_dir = fullfile(out_root, 'product_configs', sys_vendor);
conf_file = fullfile(conf_dir, [product_name '.conf']);
ensure_dir(fullfile(cpath4, 'eq_iir'));
ensure_dir(fullfile(cpath4, 'eq_fir'));
ensure_dir(conf_dir);

script_dir = fileparts(mfilename('fullpath'));
ctl_root = fullfile(script_dir, '..', '..', '..', '..', 'tools', 'ctl', 'ipc4');
ctl_iir_dir = fullfile(ctl_root, 'eq_iir');
ctl_fir_dir = fullfile(ctl_root, 'eq_fir');
ensure_dir(ctl_iir_dir);
ensure_dir(ctl_fir_dir);
iir_txt = fullfile(ctl_iir_dir, [base '_iir.txt']);
fir_txt = fullfile(ctl_fir_dir, [base '_fir.txt']);

enable_common_paths(script_dir, true);

%% Base equalizer setup
eq = sof_eq_defaults();
eq.fs = 48e3;
eq.logsmooth_plot = 1.0;
eq.logsmooth_eq = 1.0;
eq.enable_iir = 1;
eq.enable_fir = 1;
eq.iir_norm_type = 'program_noise';
eq.iir_norm_offs_db = 0;
eq.fir_norm_type = 'program_noise';
eq.fir_norm_offs_db = 0;
eq.iir_scaling = 'program_noise';
eq.p_fmin = 20;
eq.p_fmax = 20e3;

%% Parametric target: keep the corrected response band-limited so the fit
%% does not chase noise below 80 Hz (below the speaker's useful range) or
%% brighten the top octave. HP2 80 Hz rolls off sub-bass in the target,
%% LP2 10 kHz tames the highs. Both the IIR fit and the FIR
%% design in sof_eq_compute honor eq.t_db that this generates.
eq.parametric_target_response = [ ...
	eq.PEQ_HP2  80    0  0; ...
	eq.PEQ_LP2  10000   0  0; ...
];

%% Load measurement, fit IIR + FIR, compute the final response and export
eq = load_measurement(eq, meas_file);
eq = design_iir_levy_sm(eq, iir_opt);
eq = configure_fir(eq);
eq = sof_eq_compute(eq);
sof_eq_plot(eq, 1);
export_blobs(eq, cpath4, iir_txt, iir_bin, fir_txt, fir_bin);
write_product_conf(conf_file, sys_vendor, product_name, endpoint, base, eq);

%% Output level check of the quantized blobs with the IEC 60268-1 simulated
%% programme signal at 0 dBFS peak. A different random seed than in the
%% normalization gives an independent check. A positive peak is clipping.
x_psn = sof_iec60268_program_noise(eq.fs, eq.norm_program_noise_s, ...
				   eq.norm_program_noise_crest, 2);
r_psn = sof_eq_clip_test(iir_txt, fir_txt, x_psn, eq.fs, ...
			 'IEC 60268-1 programme noise, 0 dBFS peak, seed 2');
if r_psn.margin_db < 0
	printf('The EQ clips the programme noise by %.1f dB, lower the EQ gain by at least that.\n', ...
	       -r_psn.margin_db);
else
	printf('Programme noise margin %.1f dB.\n', r_psn.margin_db);
end

enable_common_paths(script_dir, false);

printf('\n');
printf('To install these blobs into alsa-ucm-conf, copy the contents of\n');
printf('%s/ recursively into alsa-ucm-conf/ucm2/blobs/sof:\n', out_root);
printf('    cp -r %s/* <alsa-ucm-conf>/ucm2/blobs/sof/\n', out_root);
printf('sof-ctl text dumps written under tools/ctl/ipc4/eq_{iir,fir}/.\n');

end

%% -----------------------------------------------------------------------
%% Measurement loading
%% -----------------------------------------------------------------------
function eq = load_measurement(eq, meas_file)
%% meas_file is either a single path or a cell array of paths. Each file
%% is loaded and its response columns (if more than one) are averaged
%% into a single trace, then the per-file traces are averaged together.
%% All files must share the exact same frequency grid; any mismatch
%% aborts before any fit is attempted.
if iscell(meas_file)
	files = meas_file;
elseif ischar(meas_file)
	files = { meas_file };
else
	error(['meas_file must be a char path or a cell array of ' ...
	       'char paths (got %s)'], class(meas_file));
end

if isempty(files)
	error('meas_file must not be an empty cell array');
end
for k = 1:numel(files)
	if ~ischar(files{k}) || isempty(files{k})
		error(['meas_file{%d} must be a non-empty char path ' ...
		       '(got %s)'], k, class(files{k}));
	end
end

f_ref = [];
m_stack = [];
for k = 1:numel(files)
	fn = files{k};
	if ~exist(fn, 'file')
		error('Measurement file not found: %s', fn);
	end
	[~, ~, ext] = fileparts(fn);
	switch lower(ext)
	case {'.xls', '.xlsx', '.xlsm', '.ods'}
		pkg load io;
		meas = xlsread(fn);
	otherwise
		%% dlmread with no explicit delimiter auto-detects whitespace or
		%% comma separation, which covers both the sof_mls_freq_resp.m
		%% output and legacy whitespace-delimited measurement files.
		meas = dlmread(fn);
	end
	if size(meas, 2) < 2
		error('%s must have at least a frequency column and one response column', ...
		      fn);
	end
	f_k = meas(:, 1);
	if size(meas, 2) == 2
		m_k = meas(:, 2);
	else
		m_k = mean(meas(:, 2:end), 2);
		fprintf('Averaged %d response columns from %s\n', ...
		        size(meas, 2) - 1, fn);
	end
	if isempty(f_ref)
		f_ref = f_k;
		m_stack = m_k;
	else
		if ~isequal(size(f_k), size(f_ref)) || any(f_k(:) ~= f_ref(:))
			error(['Frequency grid of %s does not match %s. ' ...
			       'All measurement files must share the same ' ...
			       '[freq, resp...] grid.'], fn, files{1});
		end
		m_stack = [m_stack, m_k];
	end
end

eq.raw_f = f_ref;
if size(m_stack, 2) == 1
	eq.raw_m_db = m_stack;
else
	eq.raw_m_db = mean(m_stack, 2);
	fprintf('Averaged %d measurement files\n', size(m_stack, 2));
end
end

%% -----------------------------------------------------------------------
%% FIR configuration for mid-band residual correction
%% -----------------------------------------------------------------------
function eq = configure_fir(eq)
%% The IIR takes care of the bass and the main mid band
%  corrections. Whatever residual vs. the target is left after the IIR
%  (fir_compensate_iir = 1 in the defaults) is picked up here by a short
%  minimum-phase FIR limited to [fmin_fir, fmax_fir], so it does not
%  spend taps on the LF/HF regions the IIR already handles or where the
%  measurement is unreliable. The linear phase FIR is used instead if the
%  minimum phase design fails to follow the target.
eq.fir_length = 63;
eq.fir_beta = 10;
eq.fir_minph = 2;
eq.fir_autoband = 0;
eq.fmin_fir = 400;
eq.fmax_fir = 7000;
fprintf('FIR: length=%d taps, mid band [%d, %d] Hz\n', ...
        eq.fir_length, eq.fmin_fir, eq.fmax_fir);
end

%% -----------------------------------------------------------------------
%% IIR + FIR blob packing and export
%% -----------------------------------------------------------------------
function export_blobs(eq, cpath, iir_txt, iir_bin, fir_txt, fir_bin)
%% Two-channel blob with a single shared response. Both channels are
%% assigned to response 0, which suits identical L/R drivers on a
%% single endpoint. For endpoints with distinct per-channel tuning,
%% pass num_responses > 1 and adjust assign_response accordingly.
%%
%% iir_bin / fir_bin are relative to `cpath` (the UCM staging tree),
%% iir_txt / fir_txt are full paths to the sof-ctl text dumps under
%% tools/ctl/ipc4/eq_{iir,fir}/ and are written as-is.
channels_in_config = 2;
num_responses = 1;
assign_response = [0 0];

%% IIR blob
qopt = struct('scaling', eq.iir_scaling, 'margin_db', eq.iir_scaling_margin_db, ...
	      'fs', eq.fs, 'crest', eq.norm_program_noise_crest, 't', eq.norm_program_noise_s);
bq_iir = sof_eq_iir_blob_quant(eq.p_z, eq.p_p, eq.p_k, qopt);
bm_iir = sof_eq_iir_blob_merge(channels_in_config, num_responses, ...
                               assign_response, bq_iir);
bp_iir = sof_eq_iir_blob_pack(bm_iir, 4);  % IPC4
sof_alsactl_write(iir_txt, bp_iir);
sof_ucm_blob_write(fullfile(cpath, iir_bin), bp_iir);

%% FIR blob
bq_fir = sof_eq_fir_blob_quant(eq.b_fir);
bm_fir = sof_eq_fir_blob_merge(channels_in_config, num_responses, ...
                               assign_response, bq_fir);
bp_fir = sof_eq_fir_blob_pack(bm_fir, 4);  % IPC4
sof_alsactl_write(fir_txt, bp_fir);
sof_ucm_blob_write(fullfile(cpath, fir_bin), bp_fir);
end

%% -----------------------------------------------------------------------
%% UCM product configuration
%% -----------------------------------------------------------------------
function write_product_conf(conf_file, sys_vendor, product_name, endpoint, base, eq)
ep_cap = capitalize(endpoint);
% The SOF UCM dsp.conf uses different variable names for the HDA analog
% and the SoundWire endpoints, e.g. PostMixerAnalogPlaybackSpeakerIirBlob
% vs. PostMixerSpeakerPlaybackIirBlob. Define both so the same generated
% file works with either codec type, the unused pair is ignored by UCM.
iir_keys = {sprintf('Define.PostMixerAnalogPlayback%sIirBlob', ep_cap), ...
            sprintf('Define.PostMixer%sPlaybackIirBlob', ep_cap)};
fir_keys = {sprintf('Define.PostMixerAnalogPlayback%sFirBlob', ep_cap), ...
            sprintf('Define.PostMixer%sPlaybackFirBlob', ep_cap)};
iir_path = sprintf('/usr/share/alsa/ucm2/blobs/sof/ipc4/eq_iir/%s_iir.bin', base);
fir_path = sprintf('/usr/share/alsa/ucm2/blobs/sof/ipc4/eq_fir/%s_fir.bin', base);

fid = fopen(conf_file, 'w');
if fid < 0
	error('Could not open %s for writing', conf_file);
end
fprintf(fid, '# Add bespoke %s equalizer for %s %s\n', endpoint, sys_vendor, product_name);
fprintf(fid, '#\n');
fprintf(fid, '# This file was generated with %s.m\n', mfilename());
fprintf(fid, '#\n');
fprintf(fid, '# IIR is a high-pass filter and a Levy + Steiglitz-McBride fitted IIR, FIR\n');
fprintf(fid, '# carries the mid-band residual correction, see:\n');
fprintf(fid, '# https://github.com/thesofproject/sof/tree/main/src/audio/eq_iir/tune\n');
fprintf(fid, '#\n');
fprintf(fid, '# IIR parametric stages:\n');
fprintf(fid, '#     type    fc [Hz]    gain [dB]      Q\n');
for i = 1:size(eq.peq, 1)
	fprintf(fid, '#     %-4s  %8.1f     %+6.2f     %5.2f\n', ...
	        peq_short_name(eq, eq.peq(i, 1)), ...
	        eq.peq(i, 2), eq.peq(i, 3), eq.peq(i, 4));
end
if ~isempty(eq.iir_extra_zpk)
	fprintf(fid, '# Fitted IIR poles:\n');
	p = eq.iir_extra_zpk{2};
	p = p(imag(p) >= 0);
	for i = 1:numel(p)
		fprintf(fid, '#     f = %7.1f Hz  r = %.4f\n', ...
		        abs(angle(p(i))) * eq.fs / (2 * pi), abs(p(i)));
	end
end
fprintf(fid, '#\n');
fprintf(fid, '# FIR parameters:\n');
fprintf(fid, '#     length      = %d taps\n', eq.fir_length);
fprintf(fid, '#     kaiser beta = %g\n', eq.fir_beta);
fprintf(fid, '#     minph       = %d\n', eq.fir_minph_used);
fprintf(fid, '#     band        = [%g, %g] Hz\n', eq.fmin_fir, eq.fmax_fir);
fprintf(fid, '\n');
fprintf(fid, '# HDA analog endpoint\n');
fprintf(fid, '%s "%s"\n', iir_keys{1}, iir_path);
fprintf(fid, '%s "%s"\n', fir_keys{1}, fir_path);
fprintf(fid, '\n');
fprintf(fid, '# SoundWire endpoint\n');
fprintf(fid, '%s "%s"\n', iir_keys{2}, iir_path);
fprintf(fid, '%s "%s"\n', fir_keys{2}, fir_path);
fclose(fid);
fprintf('Wrote %s\n', conf_file);
end

function s = sanitize_name(field_name, s)
% Lower case, replace any non-alphanumeric run with a single underscore, and
% trim leading/trailing underscores. e.g. 'Acme Ltd.' -> 'acme_ltd',
% 'Model 100' -> 'model_100'.
%
% Error out if the result is empty (input had no ASCII letters or digits,
% e.g. a non-ASCII-only DMI value). Otherwise the blob base name would
% collapse to something like 'speaker__' and every product with such a
% DMI value would land on the same blob path.
raw = s;
s = lower(s);
s = regexprep(s, '[^a-z0-9]+', '_');
s = regexprep(s, '^_+|_+$', '');
if isempty(s)
	error(['%s "%s" has no ASCII letters or digits and would produce ' ...
	       'an empty blob name component; please pass a value that ' ...
	       'contains at least one [a-z0-9] character.'], field_name, raw);
end
end

function validate_dmi_field(field_name, s)
% Reject DMI values that would escape the output tree or otherwise produce
% a bad directory / file name when used verbatim. Path separators and the
% special names '.' and '..' are refused; any other printable UTF-8 string
% is accepted because DMI content is noisy in the wild.
if ~ischar(s) || isempty(s)
	error('%s must be a non-empty string', field_name);
end
if any(s == '/') || any(s == '\')
	error('%s must not contain path separators: "%s"', field_name, s);
end
if strcmp(s, '.') || strcmp(s, '..')
	error('%s must not be "." or "..": "%s"', field_name, s);
end
if any(s < 32)
	error('%s must not contain control characters', field_name);
end
end

function validate_endpoint(s)
% endpoint becomes part of the UCM key Define.PostMixer<Endpoint>Playback...
% and a component of blob file names, so restrict it to a plain letters-only
% identifier. Extend the pattern here if a new endpoint naming scheme is
% needed.
if ~ischar(s) || isempty(s)
	error('endpoint must be a non-empty string');
end
if isempty(regexp(s, '^[A-Za-z]+$', 'once'))
	error('endpoint must be letters only (e.g. speaker, headphone): "%s"', s);
end
end

function s = capitalize(s)
if isempty(s)
	return;
end
s = [upper(s(1)), lower(s(2:end))];
end

function ensure_dir(d)
if ~exist(d, 'dir')
	[ok, msg] = mkdir(d);
	if ~ok
		error('mkdir %s failed: %s', d, msg);
	end
end
end

function enable_common_paths(script_dir, enable)
% sof_eq_paths() addpath/rmpaths a relative '../../../../tools/tune/common'
% that is resolved against the current working directory, so it only works
% when called from src/audio/eq_iir/tune/. Do a scoped cd to script_dir so
% the (dis)enable resolves correctly regardless of the caller's CWD.
% onCleanup restores the original directory even if sof_eq_paths errors.
orig_dir = pwd();
cleanup = onCleanup(@() cd(orig_dir));  %#ok<NASGU>
cd(script_dir);
sof_eq_paths(enable);
end

function name = peq_type_name(eq, type_num)
% Look up the PEQ_* field name whose value matches type_num, using the
% constants that sof_eq_defaults() already stored on the eq struct. This
% keeps the mapping in sync with sof_eq_define_parametric_eq.m without
% duplicating the enum here.
fns = fieldnames(eq);
for k = 1:numel(fns)
	if strncmp(fns{k}, 'PEQ_', 4) && isnumeric(eq.(fns{k})) && ...
	   isscalar(eq.(fns{k})) && eq.(fns{k}) == type_num
		name = fns{k};
		return;
	end
end
name = sprintf('PEQ_%d', type_num);
end

function name = peq_short_name(eq, type_num)
% Same lookup as peq_type_name but with the 'PEQ_' prefix stripped, e.g.
% 'HP2' or 'LS2', for compact human-readable summaries in the .conf header.
name = peq_type_name(eq, type_num);
if strncmp(name, 'PEQ_', 4)
	name = name(5:end);
end
end


%% -----------------------------------------------------------------------
%% Levy + Steiglitz-McBride fit of the IIR biquads
%% -----------------------------------------------------------------------
function eq = design_iir_levy_sm(eq, iir_opt)
%% Fixed HP2 to protect the speaker, then a general IIR of order
%  2 * n_bq fitted to the rest of the desired response. The desired boost
%  is limited to max_boost above the mid band level, and narrow boosts to
%  dip_db above the 1 octave smoothed response, so that the fit does not
%  fill deep notches that depend on the measurement position. The same
%  limits are passed to the FIR design with eq.err_max_db so that the FIR
%  does not restore the boosts that were excluded from the IIR.
hp_fc = 80;
opt.n_bq = 3;			% plus the HP2, 4 biquads in total
opt.fixed = [eq.PEQ_HP2, hp_fc, 0, 0];
opt.fmin = 150;
opt.fmax = 8000;
opt.f_lo = 100;
opt.f_hi = 12000;
opt.w_edge = 0.3;
opt.noct = 1/3;
opt.max_boost = 12;
opt.dip_db = 3;
opt.lambda = 0.75;		% about Bark scale warping at 48 kHz
opt.iter = 10;
opt.nfft = 4096;
fn = fieldnames(iir_opt);
for i = 1:numel(fn)
	opt.(fn{i}) = iir_opt.(fn{i});
end

%% Desired EQ response from a pass with the HP2 only
eq0 = eq;
eq0.peq = opt.fixed;
eq0.iir_extra_zpk = {};
eq0.enable_fir = 0;
eq0 = sof_eq_compute(eq0);

[z, p, k, info] = sof_eq_levy_sm_fit(eq0.f, eq0.err_db, eq.fs, opt);
pp = p(imag(p) >= 0);
for i = 1:numel(pp)
	printf('  IIR pole %d: f=%7.1f Hz  r=%.4f\n', i, ...
	       abs(angle(pp(i))) * eq.fs / (2 * pi), abs(pp(i)));
end
eq.peq = opt.fixed;
eq.iir_extra_zpk = {z, p, k};
eq.err_max_db = reshape(info.d_max, size(eq0.err_db));
end
