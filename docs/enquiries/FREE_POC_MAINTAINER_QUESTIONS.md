# Free-POC maintainer questions (DRAFT, NOT SENT)

**Nothing here has been sent, posted or filed. Do not contact anyone without separate written approval.** Placeholders: [COMPANY], [CONTACT], [AUTHORISED SIGNATORY]. Not legal advice. Replies are statements, not licences. Do not describe any model as cleared. No personal or project-identifying data in the final text. Public issue trackers disclose interest; reviewer picks channel.

Common intro: [COMPANY] is evaluating face models for an internal, no-cost proof of concept on an RK3588 NPU digital-signage player. Planned uses: (1) internal evaluation; (2) offline ONNX-to-RKNN conversion; (3) on-device inference without cloud transfer; (4) possibly later commercial deployment; (5) possibly later redistribution of weights in an app package. We are not asking for a paid licence now.

## A. OpenCV Zoo maintainers: SFace
File `face_recognition_sface_2021dec.onnx`, SHA-256 `0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79`.
1. Which dataset(s) were these exact weights trained on?
2. The directory carries an Apache-2.0 notice; do the contributors confirm they had the right to license the weights under it, given the original SFace repo (`zhongyy/SFace`) has no licence file?
3. Do those training-data terms restrict company-sponsored evaluation, converted (RKNN) copies or redistribution?
4. Is there a statement from the original authors we can cite?

## B. fal: AuraFace-v1
File `glintr100.onnx`, SHA-256 `a7933ea5330113b01c9b60351d8f4c33003f145d8470ac5f0e52ee2effe25c60`.
1. Is Apache-2.0 intended to cover this file for internal evaluation, conversion to other formats (RKNN), commercial inference and redistribution?
2. Who owns or licensed the "commercial dataset" and does that licence allow models trained on it to be released under Apache-2.0 for any use?
3. Which repo files are derived from InsightFace models (e.g. detector) and which are fal's own?
4. Is the training recipe/dataset provenance available, or a written statement we can cite?
5. Any attribution or notice requirements?

## C. YuNet / OpenCV Zoo (detector)
Files: current `face_detection_yunet_*.onnx` (hash to be copied from the hub at send time).
1. Which dataset(s) were these exact weights trained on (WIDER FACE?) and does its cc by-nc-nd statement affect use or redistribution of the weights?
2. Confirm MIT covers the weights as well as code.

## D. biubug6 / Rockchip (RetinaFace), see Enquiry 2 (unchanged).

## E. Optional, only if wanted: Idiap (EdgeFace)
EdgeFace is CC BY-NC-SA 4.0. Ask whether company-sponsored internal evaluation (no redistribution) is permitted, in writing. Do not assume it is.
