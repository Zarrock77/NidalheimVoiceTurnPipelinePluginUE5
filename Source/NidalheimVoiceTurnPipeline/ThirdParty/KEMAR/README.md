# KEMAR head measurements

`Private/NidalheimVoiceHeadTable.inl` (the filters a head and its outer ears give a sound from each
direction) is derived from the "compact" set of:

> Bill Gardner and Keith Martin, "HRTF Measurements of a KEMAR Dummy-Head Microphone",
> MIT Media Lab, 1994. https://sound.media.mit.edu/resources/KEMAR.html

The data is copyright 1994 by the MIT Media Laboratory. It is provided free with no restrictions on use,
provided the authors are cited when the data is used in any research or commercial application.

To rebuild the table (Python 3 with numpy and scipy), unpack `compact.zip` from the page above, then:

    python BuildHeadTable.py <unpacked folder> ../../Private/NidalheimVoiceHeadTable.inl
