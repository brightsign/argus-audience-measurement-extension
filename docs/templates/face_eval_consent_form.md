# Volunteer information and consent sheet: face-matching technical test

> **TEMPLATE for review by the authorised privacy / legal reviewer. Not legal advice and not an approved form.** Bracketed items are placeholders to be completed by the reviewer and the data owner. Nobody is to be photographed until this sheet has been approved and signed (`docs/FACE_EVAL_DATASET_PLAN.md`). The signed original is kept by the data owner, separately from the photographs; the photographs and the manifest carry only a pseudonymous label (P001, P002), never your name.

## 1. What this is
We are testing whether a computer program can tell whether two photographs show the same person. The test is **internal and technical**. It is not a product, not a service to customers, and no decision about you is made from it. [COMPANY] is the organisation responsible for your data ("data owner"): [DATA OWNER / CONTACT PLACEHOLDER].

## 2. What we would ask you to do
Be photographed [N, normally 3] times by [CUSTODIAN NAME] with a camera or phone of the project (different head angles and lighting, a neutral and a smiling expression), and, for one photograph, together with the other volunteer. You must be **18 or older**.

## 3. What data is created
* The photographs (a photograph of your face is **biometric data** in many countries).
* From the photographs: copies resized into test images, cut-out face crops, numeric "face templates" (a list of numbers describing a face) and their comparison scores.
* A record that you consented (reference and date), and a pseudonymous label. Your name is **not** stored with the images.

## 4. Where it is kept and who can see it
* **Only** on [ENCRYPTED HOST / DIRECTORY PLACEHOLDER], a computer controlled by [CUSTODIAN NAME], with access limited to: [ACCESS LIST PLACEHOLDER].
* **Never** sent to the cloud, to an online service, by e-mail, or to anyone outside that list. It is not published and not used to train any model. It is not shown on a BrightSign player or advertisement screen in public. [IF A TEST PLAYER IS USED LATER: the images are copied to a physically controlled test player on a closed network and removed afterwards.]
* The comparison uses pretrained models that run **on the computer**; they do not send your images anywhere. The software is not used to identify you by name.

## 5. How long, and deletion
All photographs and everything derived from them (resized images, crops, templates, scores that identify a person, copies on a test player) are **deleted no later than [DELETE-BY DATE, at most 30 days after the test starts]**, or earlier when the test is finished. Deletion is recorded in a log by [CUSTODIAN NAME] and checked by [SECOND PERSON]. Summary results that contain no per-person data (for example "2 volunteers, 6 photographs, scores between X and Y") may be kept.

## 6. What the results mean
Two volunteers cannot show how accurate the software is. The test only checks that the programme runs and gives sensible-looking numbers. The result will not be used to claim accuracy, to set a decision threshold, or to approve a product.

## 7. Your rights
Taking part is **voluntary**; saying no has no consequences. You can **withdraw at any time**, before or after the photographs, by contacting [CONTACT PLACEHOLDER]: your photographs and everything derived from them will be deleted and the deletion recorded, without giving a reason. You can ask what data we hold about you and ask for a copy. Complaints may go to [DATA-PROTECTION CONTACT / AUTHORITY PLACEHOLDER].

## 8. Consent
Please tick each box:

- [ ] I am 18 or older.
- [ ] I have read this sheet and could ask questions.
- [ ] I agree to be photographed and to the processing in sections 2-5 for this internal technical test only.
- [ ] I understand that I can withdraw at any time and that my data will then be deleted.
- [ ] I agree that a photograph of me together with another volunteer may be taken and used in this test. *(delete if not applicable)*

Participant: ______________________ (printed name, kept only on this form)  Signature: ______________________  Date: ____________

Pseudonymous label assigned by the custodian (not shown to the participant's colleagues): P____

Custodian: ______________________  Signature: ______________________  Date: ____________

Consent reference (entered in the manifest as `consent_ref`): CF-____
