#ifndef FILE_EXTERNAL_TOOLS_H
#define FILE_EXTERNAL_TOOLS_H
#include <vector>
#include <list>
#include <map>
#include <string>
#include <boost/shared_ptr.hpp>

#include "ExternalToolsEventSource.h"


class ExternalTools;
typedef boost::shared_ptr<ExternalTools> ExternalToolsPtr;

class ExternalTool
{
public:
	ExternalTool() :
		m_bAllowMultiple(false), m_bSeparateProcess(false),
		m_bTargetImages(true), m_bTargetVideos(true),
		m_bShowOutput(false), m_bShowErrors(false), m_bShowOnlyOnError(false),
		m_iID(-1) {};
	ExternalTool(std::string name, std::string tooltip, std::string icon,
		std::string cmd, bool bSupportsMult, bool bShowOutput, bool bShowErrors, bool bShowOnlyOnError = false, std::string shortcut = "") :
		m_strName(name), m_strTooltip(tooltip), m_strCmd(cmd), m_strIcon(icon),
		m_bAllowMultiple(bSupportsMult),
		m_bSeparateProcess(!bSupportsMult),
		m_bTargetImages(true),
		m_bTargetVideos(true),
		m_bShowOutput(bShowOutput), m_bShowErrors(bShowErrors),
		m_bShowOnlyOnError(bShowOnlyOnError), m_strShortcut(shortcut),
		m_iID(-1)
		{};

	~ExternalTool(){};

	std::string GetName() const {return m_strName;}
	void        SetName(std::string name){m_strName = name;}
	
	std::string GetCategory() const {return m_strCategory;}
	void        SetCategory(std::string cat){m_strCategory = cat;}

	std::string GetTooltip() const{return m_strTooltip;}
	void        SetTooltip(std::string tooltip){m_strTooltip = tooltip;}

	std::string GetCmd() const{return m_strCmd;}
	void        SetCmd(std::string cmd) { m_strCmd = cmd;}

	std::string GetIcon() const{return m_strIcon;}
	void        SetIcon(std::string icon) { m_strIcon = icon;}

	bool        GetAllowMultiple() const { return m_bAllowMultiple; }
	void        SetAllowMultiple(bool bAllowMultiple) { m_bAllowMultiple = bAllowMultiple; }

	bool        GetSeparateProcess() const { return m_bSeparateProcess; }
	void        SetSeparateProcess(bool bSeparateProcess) { m_bSeparateProcess = bSeparateProcess; }

	bool        GetSupportsMultiple() const { return !m_bSeparateProcess; }
	void        SetSupportsMultiple(bool bSupportsMultiple) { m_bSeparateProcess = !bSupportsMultiple; }

	bool        GetTargetImages() const { return m_bTargetImages; }
	void        SetTargetImages(bool bTargetImages) { m_bTargetImages = bTargetImages; }

	bool        GetTargetVideos() const { return m_bTargetVideos; }
	void        SetTargetVideos(bool bTargetVideos) { m_bTargetVideos = bTargetVideos; }

	std::string GetExtensions() const { return m_strExtensions; }
	void        SetExtensions(const std::string& extensions) { m_strExtensions = extensions; }

	bool        MatchesFile(const std::string& filepath, bool is_video) const;
	static std::vector<std::string> ParseExtensions(const std::string& exts_str);

	// Expands %f and %d into shell-quoted path arguments. A placeholder may be
	// written bare or enclosed in matching single/double quotes; both forms
	// produce the same safely escaped command.
	static std::string ExpandCommand(const std::string& command,
		const std::vector<std::string>& files,
		const std::vector<std::string>& directories);

	bool        GetShowOutput() const{return m_bShowOutput;}
	void        SetShowOutput(bool bShowOutput){m_bShowOutput = bShowOutput;}

	bool        GetShowErrors() const{return m_bShowErrors;}
	void        SetShowErrors(bool bShowErrors){m_bShowErrors = bShowErrors;}

	bool        GetShowOnlyOnError() const{return m_bShowOnlyOnError;}
	void        SetShowOnlyOnError(bool bShowOnlyOnError){m_bShowOnlyOnError = bShowOnlyOnError;}

	std::string GetShortcut() const{return m_strShortcut;}
	void        SetShortcut(const std::string& shortcut){m_strShortcut = shortcut;}

	int         GetID() const{return m_iID;}
private:
	void        SetID(int id){m_iID = id;};
	std::string m_strName;	
	std::string m_strCategory;	
	std::string m_strTooltip;	
	std::string m_strCmd;	
	std::string m_strIcon;
	bool m_bAllowMultiple;
	bool m_bSeparateProcess;
	bool m_bTargetImages;
	bool m_bTargetVideos;
	std::string m_strExtensions;
	bool m_bShowOutput;
	bool m_bShowErrors;
	bool m_bShowOnlyOnError;
	std::string m_strShortcut;
	int m_iID;
	// friend for SetID function
	friend class ExternalTools;
};

class ExternalTools : public ExternalToolsEventSource
{
public:
	~ExternalTools(){ SaveToPreferences(); };

	static ExternalToolsPtr
	               GetInstance();
	static void    Reset() { c_ExternalToolsPtr.reset(); }

	bool           AddExternalTool(ExternalTool eternal_tool);
	bool           AddExternalTool(ExternalTool eternal_tool, std::string category );

	bool           UpdateExternalTool(ExternalTool eternal_tool);
	bool           MoveUp (int id);
	bool           MoveDown (int id);

	int            GetUniqueID() const;

	const ExternalTool*
	               GetExternalTool(int id); 

	bool           Remove(int id);

	std::vector<ExternalTool> 
	               GetExternalTools(); 

	std::vector<ExternalTool>
	               GetExternalTools(std::string category);

	class ExternalToolsImpl;
	typedef boost::shared_ptr<ExternalToolsImpl> ExternalToolsImplPtr;

private:
	ExternalTools();

	void           LoadFromPreferences();
	void           SaveToPreferences();

	typedef std::map<int, ExternalTool > ExternalToolMap;
	ExternalToolMap m_mapExternalTools;

	static ExternalToolsPtr c_ExternalToolsPtr;
	ExternalToolsImplPtr m_ExternalToolsImplPtr;
};


#endif // FILE_EXTERNAL_TOOLS_H

